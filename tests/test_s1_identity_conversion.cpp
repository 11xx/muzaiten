#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/MediaRef.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/IdentityConversion.h"
#include "domain/PortableCommands.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "runtime/LibraryReader.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace Qt::StringLiterals;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;

struct StoreFixtureFile {
    static StoreFile at(const QString &path) { return StoreFile(path.toStdString()); }
};

namespace {

QByteArray readAllBytes(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return f.readAll();
}

QByteArray sha256File(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    QCryptographicHash h(QCryptographicHash::Sha256);
    h.addData(&f);
    return h.result().toHex();
}

void runSql(const QString &dbFile, const QString &sql)
{
    sqlite3 *db = nullptr;
    QCOMPARE(sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
    int persistWal = 1;
    sqlite3_file_control(db, "main", SQLITE_FCNTL_PERSIST_WAL, &persistWal);
    char *err = nullptr;
    const int rc = sqlite3_exec(db, sql.toUtf8().constData(), nullptr, nullptr, &err);
    const QString msg = err ? QString::fromUtf8(err) : QString{};
    if (err) sqlite3_free(err);
    QVERIFY2(rc == SQLITE_OK, qPrintable(msg));
}

qint64 queryInt(const QString &dbFile, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        return -1;
    const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return -1;
    const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
    return sqlite3_step(stmt) == SQLITE_ROW ? sqlite3_column_int64(stmt, 0) : -1;
}

struct RawCell {
    int type = SQLITE_NULL;
    QByteArray data;

    bool operator==(const RawCell &) const = default;
};

struct RawTableSnapshot {
    std::map<std::string, std::vector<RawCell>> rows;
    std::string error;

    [[nodiscard]] bool ok() const { return error.empty(); }
};

void dumpImmutableQuery(RawTableSnapshot &snap, const QString &dbPath,
    const std::string &keyPrefix, const char *sql, int keyCols = 1)
{
    if (!snap.ok()) return;
    sqlite3 *db = nullptr;
    const int openRc = sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr);
    const auto closeDb = qScopeGuard([&] { if (db) sqlite3_close(db); });
    if (openRc != SQLITE_OK) {
        snap.error = "Failed to open " + dbPath.toStdString() + " for " + keyPrefix + ": "
            + (db ? sqlite3_errmsg(db) : sqlite3_errstr(openRc));
        return;
    }
    sqlite3_stmt *stmt = nullptr;
    const int prepRc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (prepRc != SQLITE_OK) {
        snap.error = "Failed to prepare query for " + keyPrefix + " (" + sql + "): " + sqlite3_errmsg(db);
        return;
    }
    const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
    const int cols = sqlite3_column_count(stmt);
    if (keyCols < 1 || keyCols > cols) {
        snap.error = "Invalid key column count for " + keyPrefix;
        return;
    }
    int stepRc = SQLITE_OK;
    while ((stepRc = sqlite3_step(stmt)) == SQLITE_ROW) {
        std::string rowKey = keyPrefix;
        std::vector<RawCell> rowCols;
        rowCols.reserve(static_cast<std::size_t>(cols));
        for (int c = 0; c < cols; ++c) {
            const int type = sqlite3_column_type(stmt, c);
            QByteArray bytes;
            if (type != SQLITE_NULL) {
                if (type == SQLITE_INTEGER) {
                    bytes = QByteArray::number(static_cast<qint64>(sqlite3_column_int64(stmt, c)));
                } else {
                    const auto *blob = static_cast<const char *>(sqlite3_column_blob(stmt, c));
                    const int len = sqlite3_column_bytes(stmt, c);
                    bytes = blob ? QByteArray(blob, len) : QByteArray();
                }
            }
            if (c < keyCols) {
                rowKey.push_back(':');
                if (type == SQLITE_NULL) {
                    snap.error = "NULL primary-key column " + std::to_string(c) + " in " + keyPrefix;
                    return;
                }
                rowKey.append(bytes.toHex().constData());
            }
            rowCols.push_back(RawCell{type, std::move(bytes)});
        }
        const auto [_, inserted] = snap.rows.emplace(std::move(rowKey), std::move(rowCols));
        if (!inserted) {
            snap.error = "Duplicate row key collapsed in snapshot for " + keyPrefix;
            return;
        }
    }
    if (stepRc != SQLITE_DONE) {
        snap.error = "Query step failed for " + keyPrefix + " (" + sql + "): " + sqlite3_errmsg(db);
        return;
    }
}

RawTableSnapshot snapshotCoreImmutableTables(const QString &coreDbFile, const QString &historyDbFile)
{
    RawTableSnapshot snap;
    // Core record & MDM tables, keyed strictly by their distinct row/primary IDs.
    dumpImmutableQuery(snap, coreDbFile, "core.identity",
        "SELECT rid, public_id FROM identity ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.record",
        "SELECT rid, kind, body FROM record ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.entity",
        "SELECT rid, kind FROM entity ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.track_owner",
        "SELECT track_rid, release_rid FROM track_owner ORDER BY track_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.track",
        "SELECT track_rid, release_rid, body FROM track ORDER BY track_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.evidence",
        "SELECT rid, subject_rid, kind, origin_rid FROM evidence ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.ext",
        "SELECT rid, kind, anonymous_digest FROM ext ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.ext_about",
        "SELECT ext_rid, target_rid FROM ext_about ORDER BY ext_rid, target_rid", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.claim",
        "SELECT hex(signature), evidence_rid, subject_rid, field, value, source_origin_rid, "
        "source_generation, source_playlist_rid, lineage, carrier FROM claim ORDER BY signature", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.link",
        "SELECT rid, k, origin_rid, state, private_rid, private_derived FROM link ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.link_parent",
        "SELECT child, parent, k FROM link_parent ORDER BY child, parent", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.annotation",
        "SELECT rid, k, origin_rid, state, edit_rid FROM annotation ORDER BY rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.annotation_parent",
        "SELECT child, parent, k FROM annotation_parent ORDER BY child, parent", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.cites",
        "SELECT revision_rid, cited_rid FROM cites ORDER BY revision_rid, cited_rid", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.principal_trust",
        "SELECT origin_rid, basis FROM principal_trust ORDER BY origin_rid, basis", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.playlist",
        "SELECT playlist_rid, kind, retired, current_revision, updated_at, header FROM playlist ORDER BY playlist_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.occurrence",
        "SELECT occurrence_rid, playlist_rid, current, place, recording_rid, bound_to_rid, status, body "
        "FROM occurrence ORDER BY occurrence_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.playlist_history",
        "SELECT playlist_rid, seq, kind, record_id, body FROM playlist_history ORDER BY playlist_rid, seq", 2);
    dumpImmutableQuery(snap, coreDbFile, "core.ops_queue_doc",
        "SELECT playlist_rid, role, retired, queue_key, name, current_index, play_next_index, "
        "source_kind, source_playlist, source_name, saved_at, ring_seq, radio_session "
        "FROM ops_queue_doc ORDER BY playlist_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.ops_queue_occurrence_hint",
        "SELECT occurrence_rid, body FROM ops_queue_occurrence_hint ORDER BY occurrence_rid", 1);
    dumpImmutableQuery(snap, coreDbFile, "core.ops_observation_identity_v29",
        "SELECT extension, account, service, item, opaque_key, subject_kind, record_kind, public_id "
        "FROM ops_observation_identity_v29 "
        "ORDER BY extension, account, service, item, opaque_key, subject_kind, record_kind", 7);

    // History record & MDM tables, including all history_record bodies beyond listens.
    dumpImmutableQuery(snap, historyDbFile, "history.identity",
        "SELECT rid, public_id, required_kind FROM history_identity ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.record",
        "SELECT rid, kind, body FROM history_record ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.lineage",
        "SELECT rid, listener_id, kind FROM history_lineage ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.listen",
        "SELECT rid, history_rid, utc_order, public_id, witness, recording_id, file_id, listing_id, connection_id "
        "FROM history_listen ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.evidence",
        "SELECT rid, subject_rid, kind FROM history_evidence ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.assertion_key",
        "SELECT k, kind, first, second, third FROM history_assertion_key ORDER BY k", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.revision",
        "SELECT rid, k, state FROM history_revision ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.parent",
        "SELECT child, parent, k FROM history_parent ORDER BY child, parent", 2);
    dumpImmutableQuery(snap, historyDbFile, "history.citation",
        "SELECT revision, position, target_id FROM history_citation ORDER BY revision, position", 2);
    dumpImmutableQuery(snap, historyDbFile, "history.timeline",
        "SELECT rid, utc_order, public_id, locally_recorded FROM history_timeline ORDER BY rid", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.runtime",
        "SELECT sequence, event_id, kind, body FROM history_runtime ORDER BY sequence", 1);
    dumpImmutableQuery(snap, historyDbFile, "history.recovery_occurrence",
        "SELECT listen, occurrence FROM history_recovery_occurrence ORDER BY listen", 1);
    return snap;
}

std::optional<std::string> findPreExistingRowMutation(const RawTableSnapshot &before, const RawTableSnapshot &after)
{
    if (!before.ok()) return "Before snapshot failed: " + before.error;
    if (!after.ok()) return "After snapshot failed: " + after.error;
    for (const auto &[key, cols] : before.rows) {
        const auto it = after.rows.find(key);
        if (it == after.rows.end()) return "Pre-existing row deleted: " + key;
        if (it->second != cols) return "Pre-existing row mutated: " + key;
    }
    return std::nullopt;
}

void assertNoPreExistingRowMutated(const RawTableSnapshot &before, const RawTableSnapshot &after)
{
    QVERIFY2(before.ok(), before.error.c_str());
    QVERIFY2(after.ok(), after.error.c_str());
    const auto diff = findPreExistingRowMutation(before, after);
    QVERIFY2(!diff.has_value(), diff ? diff->c_str() : "");
}

std::set<std::string> allCoreRecordIds(const QString &coreDbFile)
{
    std::set<std::string> ids;
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(coreDbFile).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        return ids;
    const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT i.public_id FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id IS NOT NULL",
            -1, &stmt, nullptr) != SQLITE_OK) return ids;
    const auto fin = qScopeGuard([&] { sqlite3_finalize(stmt); });
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *txt = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
        if (txt) ids.emplace(txt);
    }
    return ids;
}

QString muzaitenCtlBinary()
{
    for (const char *envName : {"MUZAITEN_BINARY", "MUZAITENCTL_BINARY"}) {
        const QString fromEnv = qEnvironmentVariable(envName);
        if (!fromEnv.isEmpty()) {
            const QFileInfo info(fromEnv);
            if (info.isFile() && info.isExecutable()) return info.canonicalFilePath();
        }
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    for (const QString &candidate : {
             QDir(appDir).filePath(u"../muzaiten"_s),
             QDir(appDir).filePath(u"muzaiten"_s),
         }) {
        const QFileInfo info(candidate);
        if (info.isFile() && info.isExecutable()) return info.canonicalFilePath();
    }
    return {};
}

bool writeManifest(const QString &dirPath, const QString &id, const QJsonObject &extraFields)
{
    QDir().mkpath(dirPath);
    const QString execPath = QDir(dirPath).filePath(id + u".sh"_s);
    {
        QFile exe(execPath);
        if (!exe.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        exe.write("#!/bin/sh\nexit 0\n");
        exe.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    }
    QJsonObject manifest{
        {u"id"_s, id},
        {u"name"_s, id},
        {u"version"_s, u"1.0.0"_s},
        {u"publisher"_s, u"Test"_s},
        {u"manifest_version"_s, 1},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"executable"_s, QFileInfo(execPath).fileName()},
        {u"capabilities"_s, QJsonArray{u"media.resolve"_s, u"catalogue"_s}},
    };
    for (auto it = extraFields.constBegin(); it != extraFields.constEnd(); ++it) {
        manifest.insert(it.key(), it.value());
    }
    QFile mf(QDir(dirPath).filePath(id + u".extension.json"_s));
    if (!mf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Indented);
    return mf.write(bytes) == bytes.size();
}

QJsonObject ytmManifestServiceFields()
{
    return QJsonObject{
        {u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s}},
        {u"service_items"_s, QJsonObject{
            {u"recording"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}},
            {u"release"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"album"_s}}},
            {u"artist"_s, QJsonObject{{u"service"_s, u"youtube"_s}, {u"item"_s, u"channel"_s}}},
            {u"playlist"_s, QJsonObject{{u"service"_s, u"youtube-music"_s}, {u"item"_s, u"playlist"_s}}},
        }},
    };
}

domain::ExtensionConversionManifest ytmConversionManifest()
{
    domain::ExtensionConversionManifest m;
    m.id = "org.muzaiten.ytm";
    m.services = {"youtube-music", "youtube"};
    m.serviceItems = {
        {"recording", "youtube", "video", true},
        {"release", "youtube-music", "album", std::nullopt},
        {"artist", "youtube", "channel", std::nullopt},
        {"playlist", "youtube-music", "playlist", std::nullopt},
    };
    return m;
}

struct CliRun {
    int exitCode = -1;
    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    QJsonObject json;
    QByteArray diag() const
    {
        return "exit=" + QByteArray::number(exitCode)
            + " stdout=" + stdoutBytes
            + " stderr=" + stderrBytes;
    }
};

CliRun runMuzaitenCtl(const QString &stateRoot, const QString &runtimeDir, const std::string &generationId,
    const QStringList &args)
{
    CliRun out;
    const QString bin = muzaitenCtlBinary();
    if (bin.isEmpty()) return out;
    QProcess proc;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(u"MUZAITEN_STATE_ROOT"_s, stateRoot);
    env.insert(u"MUZAITEN_STORE_GENERATION"_s, QString::fromStdString(generationId));
    env.insert(u"XDG_RUNTIME_DIR"_s, runtimeDir);
    env.insert(u"QT_QPA_PLATFORM"_s, u"offscreen"_s);
    proc.setProcessEnvironment(env);
    proc.start(bin, args);
    if (!proc.waitForFinished(30000)) {
        proc.kill();
        proc.waitForFinished(2000);
        return out;
    }
    out.exitCode = proc.exitCode();
    out.stdoutBytes = proc.readAllStandardOutput();
    out.stderrBytes = proc.readAllStandardError();
    const auto doc = QJsonDocument::fromJson(out.stdoutBytes);
    if (doc.isObject()) out.json = doc.object();
    return out;
}

md::Bytes encodeAnchor(std::string_view id, std::string_view name = {})
{
    auto m = md::object();
    md::setMember(m, "id", md::stringValue(id));
    if (!name.empty()) md::setMember(m, "name", md::stringValue(name));
    return md::encodeRecord(m);
}

md::Bytes encodeListing(std::string_view id, std::string_view service, std::string_view key,
    std::string_view scope, std::string_view instance = {})
{
    auto m = md::object();
    md::setMember(m, "id", md::stringValue(id));
    md::setMember(m, "service", md::stringValue(service));
    md::setMember(m, "key", md::stringValue(key));
    md::setMember(m, "scope", md::stringValue(scope));
    if (!instance.empty()) md::setMember(m, "instance", md::stringValue(instance));
    return md::encodeRecord(m);
}

md::Bytes encodeLink(std::string_view id, std::string_view origin, std::int64_t atMs,
    std::string_view from, std::string_view relation, std::string_view to, std::string_view state,
    std::string_view rule = {}, std::vector<std::string> supersedes = {}, std::string_view privateDerived = {})
{
    auto m = md::object();
    md::setMember(m, "id", md::stringValue(id));
    md::setMember(m, "origin", md::stringValue(origin));
    md::setMember(m, "at", md::Value{static_cast<std::uint64_t>(atMs)});
    md::Value::Array sup;
    for (const auto &s : supersedes) sup.push_back(md::stringValue(s));
    md::setMember(m, "supersedes", md::Value{std::move(sup)});
    md::setMember(m, "from", md::stringValue(from));
    md::setMember(m, "relation", md::stringValue(relation));
    md::setMember(m, "to", md::stringValue(to));
    md::setMember(m, "state", md::stringValue(state));
    if (!rule.empty()) md::setMember(m, "rule", md::stringValue(rule));
    if (!privateDerived.empty()) {
        md::setMember(m, "sensitivity", md::stringValue("private-derived"));
        md::setMember(m, "private_derived", md::stringValue(privateDerived));
    }
    return md::encodeRecord(m);
}

md::Bytes encodePrivateMetadata(std::string_view id, std::string_view subject, std::string_view origin,
    std::int64_t atMs, std::string_view listingId, std::string_view title, std::string_view privateLabel)
{
    auto fields = md::object();
    if (!title.empty()) md::setMember(fields, "title", md::stringValue(title));
    auto source = md::object();
    if (!listingId.empty()) md::setMember(source, "listing", md::stringValue(listingId));
    else md::setMember(source, "key", md::stringValue("legacy/private"));
    auto val = md::object();
    md::setMember(val, "source", std::move(source));
    md::setMember(val, "fields", std::move(fields));
    auto attr = md::object();
    md::setMember(attr, "scope", md::stringValue("private"));
    if (!privateLabel.empty()) md::setMember(attr, "label", md::stringValue(privateLabel));
    auto body = md::object();
    md::setMember(body, "id", md::stringValue(id));
    md::setMember(body, "subject", md::stringValue(subject));
    md::setMember(body, "kind", md::stringValue("private-metadata/1"));
    md::setMember(body, "class", md::stringValue("private"));
    md::setMember(body, "method", md::stringValue("observed"));
    md::setMember(body, "at", md::Value{static_cast<std::uint64_t>(atMs)});
    md::setMember(body, "origin", md::stringValue(origin));
    md::setMember(body, "attribution", std::move(attr));
    md::setMember(body, "value", std::move(val));
    return md::encodeRecord(body);
}

md::Bytes encodeCatalogueMetadata(std::string_view id, std::string_view subject, std::string_view origin,
    std::int64_t atMs, std::string_view service, std::string_view item, std::string_view key,
    std::string_view listingRef, std::string_view fieldName, std::string_view fieldValue)
{
    auto fields = md::object();
    md::setMember(fields, fieldName, md::stringValue(fieldValue));
    auto val = md::object();
    md::setMember(val, "service", md::stringValue(service));
    md::setMember(val, "item", md::stringValue(item));
    md::setMember(val, "key", md::stringValue(key));
    md::setMember(val, "fields", std::move(fields));
    auto attr = md::object();
    md::setMember(attr, "scope", md::stringValue("public"));
    md::setMember(attr, "key", md::stringValue(std::string(service) + "/" + std::string(item) + ":" + std::string(key)));
    if (!listingRef.empty()) md::setMember(attr, "ref", md::stringValue(listingRef));
    auto body = md::object();
    md::setMember(body, "id", md::stringValue(id));
    md::setMember(body, "subject", md::stringValue(subject));
    md::setMember(body, "kind", md::stringValue("catalogue-metadata/1"));
    md::setMember(body, "method", md::stringValue("observed"));
    md::setMember(body, "at", md::Value{static_cast<std::uint64_t>(atMs)});
    md::setMember(body, "origin", md::stringValue(origin));
    md::setMember(body, "attribution", std::move(attr));
    md::setMember(body, "value", std::move(val));
    return md::encodeRecord(body);
}

md::Bytes encodeEventTimeMs(std::int64_t atMs)
{
    auto m = md::object();
    md::setMember(m, "utc", md::Value{static_cast<std::uint64_t>(atMs)});
    md::setMember(m, "precision", md::stringValue("millisecond"));
    md::setMember(m, "anchor", md::stringValue("start"));
    return md::encodeRecord(m);
}

md::Bytes sampleFingerprintBytes(std::uint32_t seed)
{
    md::Bytes out;
    out.resize(32);
    for (std::size_t i = 0; i < 8; ++i) {
        const std::uint32_t v = seed ^ static_cast<std::uint32_t>(i * 2654435761u);
        out[i * 4 + 0] = static_cast<std::uint8_t>(v & 0xffu);
        out[i * 4 + 1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[i * 4 + 2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[i * 4 + 3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
    }
    return out;
}

struct IsolatedPair {
    QTemporaryDir root;
    QString runtimeDir;
    AppPaths::Profile profile;
    domain::GenerationId generation;
    std::optional<domain::CorePath> corePath;
    std::optional<domain::HistoryPath> historyPath;
    std::string listenerId;
    std::string writerOrigin;

    IsolatedPair() : generation(domain::GenerationId::mint()) {}

    bool init(QObject *ctx)
    {
        if (!root.isValid()) return false;
        runtimeDir = root.filePath(u"run"_s);
        QDir().mkpath(runtimeDir);
        QFile::setPermissions(runtimeDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        profile = AppPaths::Profile{
            root.path().toStdString(),
            root.filePath(u"data"_s).toStdString(),
            root.filePath(u"state"_s).toStdString(),
            root.filePath(u"cache"_s).toStdString(),
            root.filePath(u"config"_s).toStdString(),
        };
        auto cp = domain::CorePath::checked(profile, generation);
        auto hp = domain::HistoryPath::checked(profile, generation);
        if (!cp || !hp) return false;
        corePath = std::move(*cp);
        historyPath = std::move(*hp);

        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto r) { ready = std::move(r); });
        if (!QTest::qWaitFor([&] { return ready.has_value(); }, 5000) || !*ready) return false;
        const auto snap = domain::CoreStore::open(*corePath);
        if (!snap) return false;
        const auto install = snap->installation();
        if (!install) return false;
        listenerId = install->listener;
        writerOrigin = install->writerOrigin;
        (void)ctx;
        bool closed = false;
        owner.close([&] { closed = true; });
        return QTest::qWaitFor([&] { return closed; }, 5000);
    }

    template<typename Fn>
    bool withOwner(Fn &&fn)
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto r) { ready = std::move(r); });
        if (!QTest::qWaitFor([&] { return ready.has_value(); }, 5000) || !*ready) return false;
        const bool ok = fn(owner);
        bool closed = false;
        owner.close([&] { closed = true; });
        return QTest::qWaitFor([&] { return closed; }, 5000) && ok;
    }

    static bool submitSync(domain::DomainCoordinator &owner, QObject *ctx, domain::CoreCommand cmd,
        domain::CoreResult<domain::CoreCommandOutcome> *out = nullptr)
    {
        const std::string id = cmd.id;
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> res;
        const auto req = owner.submit(owner.aliveToken(), std::move(cmd), [&](auto r) { res = std::move(r); });
        Q_UNUSED(ctx);
        if (!req) {
            qWarning("submitSync(%s) submit failed: %s", id.c_str(), req.error().detail.c_str());
            return false;
        }
        if (!QTest::qWaitFor([&] { return res.has_value(); }, 15000)) {
            qWarning("submitSync(%s) timed out", id.c_str());
            return false;
        }
        const bool ok = res->has_value();
        if (!ok) {
            qWarning("submitSync(%s) rejected: code=%d detail=%s",
                id.c_str(), static_cast<int>(res->error().code), res->error().detail.c_str());
        }
        if (out) *out = std::move(*res);
        return ok;
    }

    static bool submitListenSync(domain::DomainCoordinator &owner, QObject *ctx, domain::ListenCommand cmd)
    {
        std::optional<domain::CoreResult<domain::NativeListenOutcome>> res;
        const auto req = owner.submit(owner.aliveToken(), std::move(cmd), [&](auto r) { res = std::move(r); });
        Q_UNUSED(ctx);
        if (!req) {
            qWarning("submitListenSync submit failed: %s", req.error().detail.c_str());
            return false;
        }
        if (!QTest::qWaitFor([&] { return res.has_value(); }, 10000)) return false;
        if (!res->has_value()) {
            qWarning("submitListenSync rejected: %s", res->error().detail.c_str());
            return false;
        }
        return true;
    }

    static bool exportSync(domain::DomainCoordinator &owner, QObject *ctx, domain::ExportPortable cmd)
    {
        std::optional<domain::CoreResult<domain::PairedCut>> res;
        if (!owner.submit(owner.aliveToken(), std::move(cmd), [&](auto r) { res = std::move(r); })) return false;
        Q_UNUSED(ctx);
        return QTest::qWaitFor([&] { return res.has_value(); }, 15000) && res->has_value();
    }
};

} // namespace

class TestS1IdentityConversion final : public QObject {
    Q_OBJECT

private slots:
    void appendixC3MatrixAndByteImmutability()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(extDir, u"example.fixture"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240000000LL;
        // (a) Playback-admitted YTM video + held Mahaf public youtube listing (proves public & mints youtube-music listing).
        const std::string vidA = "dQw4w9WgXcQ";
        const std::string recA_old = md::TypeId::mint("recording").format();
        const std::string lstA_old = md::TypeId::mint("listing").format();
        const std::string recA_mahaf = md::TypeId::mint("recording").format();
        const std::string lstA_mahafYt = md::TypeId::mint("listing").format();

        // (b) Playback + catalogue ("ytm") duplicate pair with split rating/preference + scope=0 proof.
        const std::string vidB = "9bZkp7q19f0";
        const std::string recB_media = md::TypeId::mint("recording").format();
        const std::string lstB_media = md::TypeId::mint("listing").format();
        const std::string recB_cat = md::TypeId::mint("recording").format();
        const std::string lstB_cat = md::TypeId::mint("listing").format();
        const std::string recB_pub = md::TypeId::mint("recording").format();
        const std::string lstB_pub = md::TypeId::mint("listing").format();

        // (c) Video pre-imported from a public Mahaf MZT (youtube-music) + older account-scoped Mahaf listing.
        const std::string vidC = "kJQP7kiw5Fk";
        const std::string recC_mahafPub = md::TypeId::mint("recording").format();
        const std::string lstC_mahafPub = md::TypeId::mint("listing").format();
        const std::string recC_mahafAcct = md::TypeId::mint("recording").format();
        const std::string lstC_mahafAcct = md::TypeId::mint("listing").format();
        const std::string recC_legacy = md::TypeId::mint("recording").format();
        const std::string lstC_legacy = md::TypeId::mint("listing").format();

        // (d) MPREb_ album (proved) + OLAK5uy_ misclassified album (quarantined).
        const std::string relValidKey = "MPREb_abc12345678";
        const std::string relOlakKey = "OLAK5uy_k1234567890abcdef";
        const std::string relValidOld = md::TypeId::mint("release").format();
        const std::string relValidPub = md::TypeId::mint("release").format();
        const std::string relOlak = md::TypeId::mint("release").format();

        // (e) UC... artist (proved) + name-<hex> artist + "media" case-folded artist.
        const std::string artValidKey = "UCuAXFkgsw1L7xaCfnd5JJOw";
        const std::string artNameKey = "name-0123456789abcdef01234567";
        const std::string artValidOld = md::TypeId::mint("artist").format();
        const std::string artValidPub = md::TypeId::mint("artist").format();
        const std::string artName = md::TypeId::mint("artist").format();
        const std::string artMedia = md::TypeId::mint("artist").format();

        // (f) Unregistered example.fixture item.
        const std::string recFix = md::TypeId::mint("recording").format();
        const std::string lstFix = md::TypeId::mint("listing").format();

        std::string playlistId;
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recA_old, recA_mahaf, recB_media, recB_cat, recB_pub,
                                  recC_mahafPub, recC_mahafAcct, recC_legacy, recFix}) {
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            }
            for (const auto &r : {relValidOld, relValidPub, relOlak}) {
                batch.records.push_back({md::RecordKind::Release, encodeAnchor(r)});
            }
            for (const auto &a : {artValidOld, artValidPub, artName, artMedia}) {
                batch.records.push_back({md::RecordKind::Artist, encodeAnchor(a, "Artist")});
            }

            // Legacy and public listings.
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstA_old, "org.muzaiten.ytm", vidA, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstA_mahafYt, "youtube", vidA, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstB_media, "org.muzaiten.ytm", vidB, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstB_cat, "ytm", vidB, "account", "org.muzaiten.ytm/conn-1/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstB_pub, "youtube-music", vidB, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstC_mahafPub, "youtube-music", vidC, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstC_mahafAcct, "youtube-music", vidC, "account", "mahaf:acct-1")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstC_legacy, "org.muzaiten.ytm", vidC, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstFix, "example.fixture", "fx-1", "account", "example.fixture/conn-1/recording/recording")});

            // listing-of links.
            auto addListingOf = [&](std::string_view l, std::string_view r) {
                batch.records.push_back({md::RecordKind::Link,
                    encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, l, "listing-of", r, "accepted")});
            };
            addListingOf(lstA_old, recA_old);
            addListingOf(lstA_mahafYt, recA_mahaf);
            addListingOf(lstB_media, recB_media);
            addListingOf(lstB_cat, recB_cat);
            addListingOf(lstB_pub, recB_pub);
            addListingOf(lstC_mahafPub, recC_mahafPub);
            addListingOf(lstC_mahafAcct, recC_mahafAcct);
            addListingOf(lstC_legacy, recC_legacy);
            addListingOf(lstFix, recFix);

            // Private metadata (must be retained and NEVER copied into catalogue-metadata/1).
            batch.records.push_back({md::RecordKind::Evidence,
                encodePrivateMetadata(md::TypeId::mint("evidence").format(), recA_old, pair.writerOrigin,
                    nowMs, lstA_old, "Private Title A", "Secret Account Label")});
            // Public catalogue-metadata/1 on proved public entities (albums/artists/recordings).
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), recA_mahaf, pair.writerOrigin,
                    nowMs, "youtube", "video", vidA, lstA_mahafYt, "title", "Never Gonna Give You Up")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), recB_pub, pair.writerOrigin,
                    nowMs, "youtube", "video", vidB, lstB_pub, "title", "Public Track B")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), recC_mahafPub, pair.writerOrigin,
                    nowMs, "youtube", "video", vidC, lstC_mahafPub, "title", "Public Track C")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), relValidPub, pair.writerOrigin,
                    nowMs, "youtube-music", "album", relValidKey, {}, "title", "Public Album")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), artValidPub, pair.writerOrigin,
                    nowMs, "youtube", "channel", artValidKey, {}, "name", "Public Artist")});

            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-c3", std::move(batch), {}}))
                return false;

            // Chromaprint/1 on lstA_old.
            domain::AdmitListingChromaprint fpCmd;
            fpCmd.listing = lstA_old;
            fpCmd.recording = recA_old;
            fpCmd.algorithm = 2;
            fpCmd.durationMs = 213000;
            fpCmd.fingerprint = sampleFingerprintBytes(0x11223344u);
            fpCmd.at = nowMs;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-fp-a", std::move(fpCmd), {}}))
                return false;

            // Private RGBA image on recA_old (flagged as legacy_private_images_flagged).
            domain::AdmitArtworkObservation artCmd;
            artCmd.recording = recA_old;
            artCmd.service = "org.muzaiten.ytm";
            artCmd.artworkKey = "art-legacy-a";
            artCmd.sha256.fill(0x42);
            artCmd.width = 192;
            artCmd.height = 192;
            artCmd.format = "rgba";
            artCmd.pdq.fill(0x10);
            artCmd.pdq[32] = 90;
            artCmd.at = nowMs;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-art-a", std::move(artCmd), {}}))
                return false;

            // Personal signals on A (rating, preference, never_radio, history_listen) and split B (rating vs preference).
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, recA_old, nowMs, domain::RatingEdit{80U}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, recA_old, nowMs + 1, domain::PreferenceEdit{domain::Preference::Like}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-radio-a",
                    domain::EditRadioAnnotations{domain::RadioAnnotation::NeverRadio, nowMs + 2, {{recA_old, true}}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, recB_media, nowMs + 3, domain::RatingEdit{90U}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, recB_cat, nowMs + 4, domain::PreferenceEdit{domain::Preference::Like}}, {}}))
                return false;
            if (!IsolatedPair::submitListenSync(owner, this, domain::ListenCommand{
                    md::TypeId::mint("listen").format(), recA_old, encodeEventTimeMs(nowMs + 5), {}}))
                return false;

            // Core playlist with bound_to=lstA_old + unbound occurrence.
            domain::CreatePlaylist pl;
            pl.name = "C3 Test Playlist";
            auto makeOcc = [](std::string_view rec, std::string_view bound) {
                auto o = md::object();
                md::setMember(o, "status", md::stringValue("resolved"));
                md::setMember(o, "recording", md::stringValue(rec));
                if (!bound.empty()) md::setMember(o, "bound_to", md::stringValue(bound));
                auto disp = md::object();
                md::setMember(disp, "title", md::stringValue("Song"));
                md::setMember(o, "display", std::move(disp));
                return md::encodeRecord(o);
            };
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recA_old, lstA_old)});
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recC_legacy, {})});
            domain::CoreResult<domain::CoreCommandOutcome> plOut = std::unexpected(domain::CoreError{});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-pl", domain::PlaylistCommand{pl}, {}}, &plOut)
                || !plOut || !plOut->playlistId)
                return false;
            playlistId = *plOut->playlistId;

            // Queue doc with muzaiten-ext URI hint.
            domain::QueueMetadata qm;
            qm.key = "current";
            qm.name = "Current";
            qm.currentIndex = 0;
            qm.playNextIndex = 1;
            auto hints = md::object();
            md::setMember(hints, "media_uri", md::stringValue("muzaiten-ext:org.muzaiten.ytm/" + vidA));
            md::setMember(hints, "extension_listing", md::stringValue(lstA_old));
            std::vector<domain::QueueOccurrenceInput> qInputs;
            qInputs.push_back({{}, {makeOcc(recA_old, lstA_old)}, md::encodeRecord(hints)});
            if (!IsolatedPair::submitSync(owner, this,
                    domain::CoreCommand{"seed-q", domain::QueueCommand{domain::ReplaceCurrentQueue{qm, std::move(qInputs)}}, {}}))
                return false;

            return true;
        }));

        // Seed ops_observation_identity coordinates matching legacy media/ytm + scope=0 proofs.
        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        const QString seedCoords = QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','recording','%5');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','listing','%6');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','recording','%4','recording','%7');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','recording','%4','listing','%8');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube','video','%4','recording','%9');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube-music','video','%4','listing','%10');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%11','recording','%12');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%11','listing','%13');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','album','%14','release','%15');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','album','%16','release','%17');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%18','artist','%19');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%20','artist','%21');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','artist','rick astley','artist','%22');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.fixture','conn-1','example.fixture','recording','fx-1','recording','%23');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.fixture','conn-1','example.fixture','recording','fx-1','listing','%24');")
            .arg(QString::fromStdString(vidA), QString::fromStdString(recA_old), QString::fromStdString(lstA_old))
            .arg(QString::fromStdString(vidB), QString::fromStdString(recB_media), QString::fromStdString(lstB_media))
            .arg(QString::fromStdString(recB_cat), QString::fromStdString(lstB_cat), QString::fromStdString(recB_pub), QString::fromStdString(lstB_pub))
            .arg(QString::fromStdString(vidC), QString::fromStdString(recC_legacy), QString::fromStdString(lstC_legacy))
            .arg(QString::fromStdString(relValidKey), QString::fromStdString(relValidOld))
            .arg(QString::fromStdString(relOlakKey), QString::fromStdString(relOlak))
            .arg(QString::fromStdString(artValidKey), QString::fromStdString(artValidOld))
            .arg(QString::fromStdString(artNameKey), QString::fromStdString(artName))
            .arg(QString::fromStdString(artMedia), QString::fromStdString(recFix), QString::fromStdString(lstFix));
        runSql(dbFile, seedCoords);

        const auto beforeSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));

        // Dry-run via CLI.
        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--dry-run"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.stderrBytes.constData());
        QCOMPARE(dry.json.value(u"mode"_s).toString(), u"dry-run"_s);
        QCOMPARE(dry.json.value(u"schema"_s).toString(), u"muzaiten-s1-identity-conversion/1"_s);
        const QString digest = dry.json.value(u"plan_digest"_s).toString();
        QVERIFY(domain::isValidConversionDigest(digest.toStdString()));

        const auto counts = dry.json.value(u"counts"_s).toObject();
        QCOMPARE(counts.value(u"recordings_preserved"_s).toInt(), 3);
        QCOMPARE(counts.value(u"observation_pair_conflict"_s).toInt(), 1);
        QCOMPARE(counts.value(u"listings_minted_public"_s).toInt(), 1); // vidA youtube-music listing minted beside lstA_old
        QCOMPARE(counts.value(u"listings_kept_public"_s).toInt(), 3);   // lstA_mahafYt + lstB_pub + lstC_mahafPub
        QCOMPARE(counts.value(u"mahaf_account_listings_linked"_s).toInt(), 1); // lstC_mahafAcct
        QCOMPARE(counts.value(u"releases_remapped"_s).toInt(), 1);
        QCOMPARE(counts.value(u"releases_quarantined_olak"_s).toInt(), 1);
        QCOMPARE(counts.value(u"artists_remapped_public"_s).toInt(), 1);
        QCOMPARE(counts.value(u"artists_retired_fabricated"_s).toInt(), 2);
        QCOMPARE(counts.value(u"catalogue_metadata_emitted"_s).toInt(), 0); // Private metadata is never copied into catalogue-metadata/1.
        QCOMPARE(counts.value(u"chromaprints_copied"_s).toInt(), 1);
        QCOMPARE(counts.value(u"legacy_private_metadata_retained"_s).toInt(), 1);
        QCOMPARE(counts.value(u"legacy_private_images_flagged"_s).toInt(), 1);
        QCOMPARE(counts.value(u"queue_uris_checked_unchanged"_s).toInt(), 1);
        QCOMPARE(counts.value(u"playlist_occurrences_routable"_s).toInt(), 2);
        QCOMPARE(counts.value(u"skipped_unmapped"_s).toInt(), 2); // recFix + lstFix
        QCOMPARE(counts.value(u"anomalies"_s).toInt(), 0);

        // Apply via CLI.
        const auto applied = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, digest, u"--extensions-path"_s, extDir});
        QVERIFY2(applied.exitCode == 0, applied.stderrBytes.constData());
        QCOMPARE(applied.json.value(u"mode"_s).toString(), u"apply"_s);
        QCOMPARE(applied.json.value(u"changed"_s).toBool(), true);
        QCOMPARE(applied.json.value(u"replayed"_s).toBool(), false);

        // Byte-level immutability: zero pre-existing rows edited or deleted.
        const auto afterSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));
        assertNoPreExistingRowMutated(beforeSnap, afterSnap);

        // Verify post-conversion graph, personal state preservation, and OLAK / fixture retention.
        const auto store = domain::CoreStore::open(*pair.corePath);
        QVERIFY(store);
        const auto canonB = store->canonical(domain::AliasRelation::SameAs, recB_media);
        QVERIFY(canonB);
        QVERIFY(std::ranges::binary_search(canonB->members, recB_cat));
        QVERIFY(std::ranges::binary_search(canonB->members, recB_pub));
        const std::array subjB{recB_media};
        const auto pvB = store->personalViews(pair.listenerId, subjB);
        QVERIFY(pvB && pvB->size() == 1);
        QCOMPARE(pvB->front().active.score, std::optional<unsigned>(90U));
        QCOMPARE(pvB->front().preference.value, std::optional<domain::Preference>(domain::Preference::Like));

        const auto pvA = store->personalViews(pair.listenerId, std::array{recA_old});
        QVERIFY(pvA && pvA->size() == 1);
        QCOMPARE(pvA->front().active.score, std::optional<unsigned>(80U));
        QCOMPARE(pvA->front().preference.value, std::optional<domain::Preference>(domain::Preference::Like));
        const auto nrA = store->groupedAnnotations(pair.listenerId, recA_old, domain::radioAnnotationKind(domain::RadioAnnotation::NeverRadio));
        QVERIFY(nrA && !nrA->heads.empty());
        const auto listenedA = store->hasPairedHistoryListen(recA_old);
        QVERIFY(listenedA && *listenedA);

        // Verify OLAK5uy_ and example.fixture stayed at scope=1, fabricated artists deleted from lookup index only,
        // and private-metadata/1 never leaked into catalogue-metadata/1.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='OLAK5uy_k1234567890abcdef'"), qint64(1));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND extension='example.fixture'"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE record_kind='artist' AND (account='media' OR opaque_key LIKE 'name-%')"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM evidence e JOIN record r ON r.rid=e.rid WHERE e.kind='catalogue-metadata/1' AND instr(CAST(r.body AS TEXT), 'Private Title A') > 0"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM evidence e JOIN record r ON r.rid=e.rid WHERE e.kind='catalogue-metadata/1' AND instr(CAST(r.body AS TEXT), 'Secret Account Label') > 0"), qint64(0));
        QVERIFY(store->find(artName)->has_value());
        QVERIFY(store->find(artMedia)->has_value());
    }

    void unprovedPrivateUploadStaysAccountScopedAndLaterProofConverges()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::int64_t nowMs = 1796240100000LL;
        // Private upload whose 11-char key matches youtube/video regex, with NO public proof in store.
        const std::string uploadKey = "AbCdEf01234";
        const std::string recUpload = md::TypeId::mint("recording").format();
        const std::string lstUpload = md::TypeId::mint("listing").format();
        // Proved key with held public listing in store.
        const std::string provedKey = "ZxYwVu98765";
        const std::string recProvedOld = md::TypeId::mint("recording").format();
        const std::string lstProvedOld = md::TypeId::mint("listing").format();
        const std::string recProvedPub = md::TypeId::mint("recording").format();
        const std::string lstProvedPub = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recUpload, recProvedOld, recProvedPub})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstUpload, "org.muzaiten.ytm", uploadKey, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstProvedOld, "org.muzaiten.ytm", provedKey, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstProvedPub, "youtube-music", provedKey, "public")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstUpload, "listing-of", recUpload, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstProvedOld, "listing-of", recProvedOld, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstProvedPub, "listing-of", recProvedPub, "accepted")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodePrivateMetadata(md::TypeId::mint("evidence").format(), recUpload, pair.writerOrigin,
                    nowMs, lstUpload, "My Private Locker Upload", "Locker Account")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodePrivateMetadata(md::TypeId::mint("evidence").format(), recProvedOld, pair.writerOrigin,
                    nowMs, lstProvedOld, "Private Copy Should Not Leak", "Private Label")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-r1", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','recording','%5');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','listing','%6');")
            .arg(QString::fromStdString(uploadKey), QString::fromStdString(recUpload), QString::fromStdString(lstUpload))
            .arg(QString::fromStdString(provedKey), QString::fromStdString(recProvedOld), QString::fromStdString(lstProvedOld)));

        const auto dry1 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry1.exitCode == 0, dry1.diag().constData());
        const auto c1 = dry1.json.value(u"counts"_s).toObject();
        QCOMPARE(c1.value(u"unproved_account_rows"_s).toInt(), 2); // upload recording + upload listing
        QCOMPARE(c1.value(u"recordings_preserved"_s).toInt(), 1);  // provedKey only
        QCOMPARE(c1.value(u"recordings_merged_same_as"_s).toInt(), 1);
        QCOMPARE(c1.value(u"listings_linked_same_as"_s).toInt(), 1);
        QCOMPARE(c1.value(u"catalogue_metadata_emitted"_s).toInt(), 0);

        const QString d1 = dry1.json.value(u"plan_digest"_s).toString();
        const auto apply1 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, d1, u"--extensions-path"_s, extDir});
        QVERIFY2(apply1.exitCode == 0, apply1.stderrBytes.constData());

        // Upload stays strictly account-scoped; proved key converged via same-as with rule org.muzaiten.s1-identity-conversion/1.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='AbCdEf01234'"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='AbCdEf01234'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM evidence WHERE kind='catalogue-metadata/1'"), qint64(0));
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto canonUpload = store->canonical(domain::AliasRelation::SameAs, recUpload);
            QVERIFY(canonUpload && canonUpload->members.size() == 1);
            const auto canonProved = store->canonical(domain::AliasRelation::SameAs, recProvedOld);
            QVERIFY(canonProved && std::ranges::binary_search(canonProved->members, recProvedPub));
            const auto canonLst = store->canonical(domain::AliasRelation::SameAs, lstProvedOld);
            QVERIFY(canonLst && canonLst->canonical == lstProvedPub);
        }

        // Later public proof arrives (simulating catalogue browse or public import) -> re-running converges uploadKey!
        const std::string recUploadPub = md::TypeId::mint("recording").format();
        const std::string lstUploadPub = md::TypeId::mint("listing").format();
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recUploadPub)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstUploadPub, "youtube-music", uploadKey, "public")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs + 10, lstUploadPub, "listing-of", recUploadPub, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-later-proof", std::move(batch), {}});
        }));

        const auto dry2 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry2.exitCode == 0, dry2.stderrBytes.constData());
        QCOMPARE(dry2.json.value(u"counts"_s).toObject().value(u"unproved_account_rows"_s).toInt(), 0);
        QCOMPARE(dry2.json.value(u"counts"_s).toObject().value(u"recordings_merged_same_as"_s).toInt(), 1);
        QVERIFY(dry2.json.value(u"planned_actions"_s).toInt() > 0);

        const auto apply2 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry2.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply2.exitCode == 0, apply2.stderrBytes.constData());
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='AbCdEf01234'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM evidence WHERE kind='catalogue-metadata/1'"), qint64(0));
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto canonUpload = store->canonical(domain::AliasRelation::SameAs, recUpload);
            QVERIFY(canonUpload && std::ranges::binary_search(canonUpload->members, recUploadPub));
        }
    }

    void v29CollisionGroupsResolveCleanly()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(extDir, u"example.unreg"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240200000LL;
        // (a) Track(0) + Recording(1) colliding on recording and listing (proved public).
        const std::string keyA = "ColA0123456";
        const std::string recA_t = md::TypeId::mint("recording").format();
        const std::string recA_r = md::TypeId::mint("recording").format();
        const std::string lstA_t = md::TypeId::mint("listing").format();
        const std::string lstA_r = md::TypeId::mint("listing").format();
        const std::string recA_pub = md::TypeId::mint("recording").format();
        const std::string lstA_pub = md::TypeId::mint("listing").format();

        // (b) Cross-kind Recording(1) + Release(2) colliding on listing (unproved -> resolved at scope=1).
        const std::string keyB = "ColB0123456";
        const std::string recB = md::TypeId::mint("recording").format();
        const std::string lstB_rec = md::TypeId::mint("listing").format();
        const std::string lstB_rel = md::TypeId::mint("listing").format();

        // (c) Unregistered colliding pair (Track(0) + Recording(1) on recording and listing).
        const std::string keyC = "unreg-col-1";
        const std::string recC_t = md::TypeId::mint("recording").format();
        const std::string recC_r = md::TypeId::mint("recording").format();
        const std::string lstC_t = md::TypeId::mint("listing").format();
        const std::string lstC_r = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recA_t, recA_r, recA_pub, recB, recC_t, recC_r})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA_t, "ytm", keyA, "account", "org.muzaiten.ytm/conn-1/video/track")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA_r, "ytm", keyA, "account", "org.muzaiten.ytm/conn-1/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA_pub, "youtube-music", keyA, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB_rec, "ytm", keyB, "account", "org.muzaiten.ytm/conn-1/item/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB_rel, "ytm", keyB, "account", "org.muzaiten.ytm/conn-1/item/release")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstC_t, "example.unreg", keyC, "account", "example.unreg/conn-1/item/track")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstC_r, "example.unreg", keyC, "account", "example.unreg/conn-1/item/recording")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstA_pub, "listing-of", recA_pub, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-col", std::move(batch), {}});
        }));

        // Downgrade to exact v29 layout with all three collision groups, then upgrade cleanly to v34.
        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        const QString v29Sql = QStringLiteral(
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE IF EXISTS ops_artwork_index;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_del;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_del;"
            "DROP TABLE IF EXISTS ops_file_summary_pending;"
            "DROP TABLE ops_observation_identity;"
            "DROP TABLE ops_observation_identity_v29;"
            "DROP TABLE ops_local_credit_artist;"
            "DELETE FROM ops_portable_listing_key WHERE instance='';"
            "%1;"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%2',0,'recording','%3');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%2',1,'recording','%4');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%2',0,'listing','%5');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%2',1,'listing','%6');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','item','%7',1,'listing','%8');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','item','%7',2,'listing','%9');"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%10',0,'recording','%11');"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%10',1,'recording','%12');"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%10',0,'listing','%13');"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%10',1,'listing','%14');"
            "PRAGMA user_version = 29;"
            "PRAGMA wal_checkpoint(TRUNCATE);")
            .arg(QString::fromUtf8(domain::detail::observationSchema[0]))
            .arg(QString::fromStdString(keyA), QString::fromStdString(recA_t), QString::fromStdString(recA_r))
            .arg(QString::fromStdString(lstA_t), QString::fromStdString(lstA_r))
            .arg(QString::fromStdString(keyB), QString::fromStdString(lstB_rec), QString::fromStdString(lstB_rel))
            .arg(QString::fromStdString(keyC), QString::fromStdString(recC_t), QString::fromStdString(recC_r))
            .arg(QString::fromStdString(lstC_t), QString::fromStdString(lstC_r));
        runSql(dbFile, v29Sql);

        // Upgrade to v34 via DomainCoordinator.
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &) { return true; }));
        QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(34));

        // Confirm observation_identity_collision BEFORE conversion on all 3 groups.
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto chkA = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"recording"_s, QString::fromStdString(keyA)}, md::RecordKind::Recording));
            QVERIFY(!chkA && chkA.error().detail == "observation_identity_collision");
            const auto chkB = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"item"_s, QString::fromStdString(keyB)}, md::RecordKind::Listing));
            QVERIFY(!chkB && chkB.error().detail == "observation_identity_collision");
            const auto chkC = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"example.unreg"_s, u"conn-1"_s, {u"example.unreg"_s, u"item"_s, QString::fromStdString(keyC)}, md::RecordKind::Recording));
            QVERIFY(!chkC && chkC.error().detail == "observation_identity_collision");
        }

        const auto beforeSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));
        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        QCOMPARE(dry.json.value(u"counts"_s).toObject().value(u"collision_groups_resolved"_s).toInt(), 5);

        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.stderrBytes.constData());
        assertNoPreExistingRowMutated(beforeSnap, snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath())));

        // Zero observation_identity_collision errors afterward, including on retired v29 account lookups!
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto resA = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::publicCoordinate(
                {u"youtube"_s, u"video"_s, QString::fromStdString(keyA)}, md::RecordKind::Recording));
            QVERIFY(resA && resA->has_value());
            const auto resAAcct = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"recording"_s, QString::fromStdString(keyA)}, md::RecordKind::Recording));
            QVERIFY(resAAcct && !resAAcct->has_value());
            const auto resB = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"item"_s, QString::fromStdString(keyB)}, md::RecordKind::Listing));
            QVERIFY(resB && resB->has_value() && **resB == lstB_rec);
            const auto resC = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"example.unreg"_s, u"conn-1"_s, {u"example.unreg"_s, u"item"_s, QString::fromStdString(keyC)}, md::RecordKind::Recording));
            QVERIFY(resC && resC->has_value());
            const auto canonC = store->canonical(domain::AliasRelation::SameAs, recC_t);
            QVERIFY(canonC && std::ranges::binary_search(canonC->members, recC_r));
        }
        // All 10 v29 retention rows survive intact; repeat dry-run is a no-op.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64(10));
        const auto dryAfter = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dryAfter.exitCode == 0, dryAfter.diag().constData());
        QCOMPARE(dryAfter.json.value(u"planned_actions"_s).toInt(), 0);
        QCOMPARE(dryAfter.json.value(u"already_converted"_s).toBool(), true);
    }

    void v29MappingRetainedAndDigestCoversAssignments()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(extDir, u"example.unreg"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240250000LL;
        // (1) Unregistered Track(0)+Recording(1) collision (reproducer for swapped IDs).
        const std::string keyUnreg = "unreg-swap-1";
        const std::string recU0 = md::TypeId::mint("recording").format();
        const std::string recU1 = md::TypeId::mint("recording").format();
        // (2) Proved Track(0)+Recording(1) collision on recording + listing.
        const std::string keyProvedCol = "SwpCol00001";
        const std::string recP0 = md::TypeId::mint("recording").format();
        const std::string recP1 = md::TypeId::mint("recording").format();
        const std::string lstP0 = md::TypeId::mint("listing").format();
        const std::string lstP1 = md::TypeId::mint("listing").format();
        const std::string recPPub = md::TypeId::mint("recording").format();
        const std::string lstPPub = md::TypeId::mint("listing").format();
        // (3) Single-row v29 promotion (recording + listing).
        const std::string keySingle = "SwpSng00002";
        const std::string recS = md::TypeId::mint("recording").format();
        const std::string lstS = md::TypeId::mint("listing").format();
        const std::string recSPub = md::TypeId::mint("recording").format();
        const std::string lstSPub = md::TypeId::mint("listing").format();
        // (4) Non-playable synthetic listing collision (Release(2)+Artist(4)) retired without active row.
        const std::string keySyn = "SwpSyn00003";
        const std::string lstSynRel = md::TypeId::mint("listing").format();
        const std::string lstSynArt = md::TypeId::mint("listing").format();
        // (5) Fabricated v29 artist + paired synthetic listing retired losslessly.
        const std::string keyFabArt = "name-abcdef0123456789abcdef01";
        const std::string artFab = md::TypeId::mint("artist").format();
        const std::string lstFabArt = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recU0, recU1, recP0, recP1, recPPub, recS, recSPub})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Artist, encodeAnchor(artFab, "Fabricated Artist")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstP0, "ytm", keyProvedCol, "account", "org.muzaiten.ytm/conn-1/video/track")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstP1, "ytm", keyProvedCol, "account", "org.muzaiten.ytm/conn-1/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPPub, "youtube-music", keyProvedCol, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstS, "org.muzaiten.ytm", keySingle, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstSPub, "youtube-music", keySingle, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstSynRel, "ytm", keySyn, "account", "org.muzaiten.ytm/conn-1/item/release")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstSynArt, "ytm", keySyn, "account", "org.muzaiten.ytm/conn-1/item/artist")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstFabArt, "ytm", keyFabArt, "account", "org.muzaiten.ytm/conn-1/artist/artist")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPPub, "listing-of", recPPub, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstSPub, "listing-of", recSPub, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-v29-map", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        const QString v29Sql = QStringLiteral(
            "DROP TABLE IF EXISTS ops_retired_listing_owner;"
            "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
            "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
            "DROP TABLE IF EXISTS ops_artwork_index;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_del;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_ins;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_upd;"
            "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_del;"
            "DROP TABLE IF EXISTS ops_file_summary_pending;"
            "DROP TABLE ops_observation_identity;"
            "DROP TABLE ops_observation_identity_v29;"
            "DROP TABLE ops_local_credit_artist;"
            "DELETE FROM ops_portable_listing_key WHERE instance='';"
            "%1;"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%2',0,'recording','%3');"
            "INSERT INTO ops_observation_identity VALUES('example.unreg','conn-1','example.unreg','item','%2',1,'recording','%4');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%5',0,'recording','%6');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%5',1,'recording','%7');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%5',0,'listing','%8');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%5',1,'listing','%9');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%10',1,'recording','%11');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%10',1,'listing','%12');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','item','%13',2,'listing','%14');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','item','%13',4,'listing','%15');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','artist','%16',4,'artist','%17');"
            "INSERT INTO ops_observation_identity VALUES('org.muzaiten.ytm','conn-1','ytm','artist','%16',4,'listing','%18');"
            "PRAGMA user_version = 29;"
            "PRAGMA wal_checkpoint(TRUNCATE);")
            .arg(QString::fromUtf8(domain::detail::observationSchema[0]))
            .arg(QString::fromStdString(keyUnreg), QString::fromStdString(recU0), QString::fromStdString(recU1))
            .arg(QString::fromStdString(keyProvedCol), QString::fromStdString(recP0), QString::fromStdString(recP1))
            .arg(QString::fromStdString(lstP0), QString::fromStdString(lstP1))
            .arg(QString::fromStdString(keySingle), QString::fromStdString(recS), QString::fromStdString(lstS))
            .arg(QString::fromStdString(keySyn), QString::fromStdString(lstSynRel), QString::fromStdString(lstSynArt))
            .arg(QString::fromStdString(keyFabArt), QString::fromStdString(artFab), QString::fromStdString(lstFabArt));
        runSql(dbFile, v29Sql);
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &) { return true; }));

        const auto dryOriginal = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dryOriginal.exitCode == 0, dryOriginal.diag().constData());
        const QString origDigest = dryOriginal.json.value(u"plan_digest"_s).toString();

        // Swap Track(0) and Recording(1) on unreg-swap-1 -> report AND plan_digest MUST change!
        runSql(dbFile, QStringLiteral(
            "UPDATE ops_observation_identity_v29 SET public_id=CASE subject_kind WHEN 0 THEN '%1' ELSE '%2' END "
            "WHERE opaque_key='%3' AND record_kind='recording'")
            .arg(QString::fromStdString(recU1), QString::fromStdString(recU0), QString::fromStdString(keyUnreg)));
        const auto drySwappedUnreg = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(drySwappedUnreg.exitCode == 0, drySwappedUnreg.diag().constData());
        const QString swapUnregDigest = drySwappedUnreg.json.value(u"plan_digest"_s).toString();
        QVERIFY(drySwappedUnreg.json != dryOriginal.json);
        QVERIFY(swapUnregDigest != origDigest);

        // Also swap Track(0) and Recording(1) on proved collision recording & listing -> digest MUST change again!
        runSql(dbFile, QStringLiteral(
            "UPDATE ops_observation_identity_v29 SET public_id=CASE subject_kind WHEN 0 THEN '%1' ELSE '%2' END "
            "WHERE opaque_key='%3' AND record_kind='recording';"
            "UPDATE ops_observation_identity_v29 SET public_id=CASE subject_kind WHEN 0 THEN '%4' ELSE '%5' END "
            "WHERE opaque_key='%3' AND record_kind='listing';")
            .arg(QString::fromStdString(recP1), QString::fromStdString(recP0), QString::fromStdString(keyProvedCol))
            .arg(QString::fromStdString(lstP1), QString::fromStdString(lstP0)));
        const auto drySwappedAll = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(drySwappedAll.exitCode == 0, drySwappedAll.diag().constData());
        const QString finalDigest = drySwappedAll.json.value(u"plan_digest"_s).toString();
        QVERIFY(finalDigest != swapUnregDigest);
        QVERIFY(finalDigest != origDigest);
        QCOMPARE(drySwappedAll.json.value(u"retired_v29_mappings"_s).toArray().size(), 12);
        QCOMPARE(drySwappedAll.json.value(u"retired_coord_mappings"_s).toArray().size(), 4);

        // Pre-swap digest MUST be refused with StaleRevision (exit 2).
        const auto staleApply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, origDigest, u"--extensions-path"_s, extDir});
        QCOMPARE(staleApply.exitCode, 2);
        QCOMPARE(staleApply.json.value(u"code"_s).toString(), u"StaleRevision"_s);

        // Apply with current digest succeeds and retains EVERY v29 row with exact swapped subject_kind -> public_id.
        const auto beforeSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));
        QVERIFY2(beforeSnap.ok(), beforeSnap.error.c_str());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, finalDigest, u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());
        assertNoPreExistingRowMutated(beforeSnap, snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath())));

        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64(12));
        QCOMPARE(queryInt(dbFile, QStringLiteral(
            "SELECT count(*) FROM ops_observation_identity_v29 WHERE opaque_key='%1' AND subject_kind=0 AND public_id='%2'")
            .arg(QString::fromStdString(keyUnreg), QString::fromStdString(recU1)).toUtf8().constData()), qint64(1));
        QCOMPARE(queryInt(dbFile, QStringLiteral(
            "SELECT count(*) FROM ops_observation_identity_v29 WHERE opaque_key='%1' AND subject_kind=1 AND public_id='%2'")
            .arg(QString::fromStdString(keyUnreg), QString::fromStdString(recU0)).toUtf8().constData()), qint64(1));
        QCOMPARE(queryInt(dbFile, QStringLiteral(
            "SELECT count(*) FROM ops_observation_identity_v29 WHERE opaque_key='%1' AND subject_kind=0 AND record_kind='recording' AND public_id='%2'")
            .arg(QString::fromStdString(keyProvedCol), QString::fromStdString(recP1)).toUtf8().constData()), qint64(1));
        QCOMPARE(queryInt(dbFile, QStringLiteral(
            "SELECT count(*) FROM ops_observation_identity_v29 WHERE opaque_key='%1' AND subject_kind=1 AND record_kind='recording' AND public_id='%2'")
            .arg(QString::fromStdString(keySingle), QString::fromStdString(recS)).toUtf8().constData()), qint64(1));
        QCOMPARE(queryInt(dbFile, QStringLiteral(
            "SELECT count(*) FROM ops_observation_identity_v29 WHERE opaque_key='%1' AND subject_kind=4 AND record_kind='artist' AND public_id='%2'")
            .arg(QString::fromStdString(keyFabArt), QString::fromStdString(artFab)).toUtf8().constData()), qint64(1));

        // Live account lookups exclude retired coordinates and return the unique active assignment.
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto singleAcct = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"media"_s, {u"org.muzaiten.ytm"_s, u"recording"_s, QString::fromStdString(keySingle)}, md::RecordKind::Recording));
            QVERIFY(singleAcct && !singleAcct->has_value());
            const auto singlePub = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::publicCoordinate(
                {u"youtube"_s, u"video"_s, QString::fromStdString(keySingle)}, md::RecordKind::Recording));
            QVERIFY(singlePub && singlePub->has_value());
            const auto synAcct = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"item"_s, QString::fromStdString(keySyn)}, md::RecordKind::Listing));
            QVERIFY(synAcct && !synAcct->has_value());
            const auto fabArtAcct = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"conn-1"_s, {u"ytm"_s, u"artist"_s, QString::fromStdString(keyFabArt)}, md::RecordKind::Artist));
            QVERIFY(fabArtAcct && !fabArtAcct->has_value());
        }

        // Repeat dry-run is a no-op; replay returns the stored receipt with retired mappings intact.
        const auto dryRepeat = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dryRepeat.exitCode == 0, dryRepeat.diag().constData());
        QCOMPARE(dryRepeat.json.value(u"planned_actions"_s).toInt(), 0);
        QCOMPARE(dryRepeat.json.value(u"already_converted"_s).toBool(), true);
        const auto replay = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, finalDigest, u"--extensions-path"_s, extDir});
        QVERIFY2(replay.exitCode == 0, replay.diag().constData());
        QCOMPARE(replay.json.value(u"replayed"_s).toBool(), true);
        QCOMPARE(replay.json.value(u"retired_v29_mappings"_s).toArray().size(), 12);
        QCOMPARE(replay.json.value(u"retired_coord_mappings"_s).toArray().size(), 4);
    }

    void unrelatedServiceProofNeverPromotesPrivateKey()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        // Declare qobuz alongside youtube-music/youtube while playable target is youtube/video.
        QJsonObject multiSvcFields = ytmManifestServiceFields();
        multiSvcFields.insert(u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s, u"qobuz"_s});
        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, multiSvcFields));

        const std::int64_t nowMs = 1796240275000LL;
        // (1) Ordinary playable group: public qobuz listing for 11-digit key must NOT prove youtube/youtube-music.
        const std::string keyOrd = "12345678901";
        const std::string recOrdYtm = md::TypeId::mint("recording").format();
        const std::string lstOrdYtm = md::TypeId::mint("listing").format();
        const std::string recOrdQob = md::TypeId::mint("recording").format();
        const std::string lstOrdQob = md::TypeId::mint("listing").format();

        // (2) v29 collision group: public qobuz listing must NOT promote colliding YTM rows to scope=0.
        const std::string keyCol = "23456789012";
        const std::string recCol0 = md::TypeId::mint("recording").format();
        const std::string recCol1 = md::TypeId::mint("recording").format();
        const std::string recColQob = md::TypeId::mint("recording").format();
        const std::string lstColQob = md::TypeId::mint("listing").format();

        // (3) Mahaf account-scoped qobuz listing must NOT be adopted into youtube-music via a public youtube listing.
        const std::string keyMahaf = "34567890123";
        const std::string recMahafQob = md::TypeId::mint("recording").format();
        const std::string lstMahafQob = md::TypeId::mint("listing").format();
        const std::string recMahafYt = md::TypeId::mint("recording").format();
        const std::string lstMahafYt = md::TypeId::mint("listing").format();

        // (4) Positive control + service_mismatch control: public youtube listing DOES prove youtube-music,
        //     while a scope=1 row with registered service='qobuz' for the same key is skipped as service_mismatch.
        const std::string keyShared = "45678901234";
        const std::string recSharedYtm = md::TypeId::mint("recording").format();
        const std::string lstSharedYtm = md::TypeId::mint("listing").format();
        const std::string recSharedYt = md::TypeId::mint("recording").format();
        const std::string lstSharedYt = md::TypeId::mint("listing").format();
        const std::string recWrongSvc = md::TypeId::mint("recording").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recOrdYtm, recOrdQob, recCol0, recCol1, recColQob,
                                  recMahafQob, recMahafYt, recSharedYtm, recSharedYt, recWrongSvc})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOrdYtm, "org.muzaiten.ytm", keyOrd, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOrdQob, "qobuz", keyOrd, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstColQob, "qobuz", keyCol, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstMahafQob, "qobuz", keyMahaf, "account", "mahaf:qobuz-acct")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstMahafYt, "youtube", keyMahaf, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstSharedYtm, "org.muzaiten.ytm", keyShared, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstSharedYt, "youtube", keyShared, "public")});
            auto addLo = [&](std::string_view l, std::string_view r) {
                batch.records.push_back({md::RecordKind::Link,
                    encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, l, "listing-of", r, "accepted")});
            };
            addLo(lstOrdYtm, recOrdYtm);
            addLo(lstOrdQob, recOrdQob);
            addLo(lstColQob, recColQob);
            addLo(lstMahafQob, recMahafQob);
            addLo(lstMahafYt, recMahafYt);
            addLo(lstSharedYtm, recSharedYtm);
            addLo(lstSharedYt, recSharedYt);
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), recOrdQob, pair.writerOrigin,
                    nowMs, "qobuz", "track", keyOrd, lstOrdQob, "title", "Unrelated Qobuz Track")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-unrel", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%4',0,'recording','%5');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','recording','%4',1,'recording','%6');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%7','recording','%8');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%7','listing','%9');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','qobuz','track','%7','recording','%10');")
            .arg(QString::fromStdString(keyOrd), QString::fromStdString(recOrdYtm), QString::fromStdString(lstOrdYtm))
            .arg(QString::fromStdString(keyCol), QString::fromStdString(recCol0), QString::fromStdString(recCol1))
            .arg(QString::fromStdString(keyShared), QString::fromStdString(recSharedYtm), QString::fromStdString(lstSharedYtm))
            .arg(QString::fromStdString(recWrongSvc)));

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const auto counts = dry.json.value(u"counts"_s).toObject();
        QCOMPARE(counts.value(u"recordings_preserved"_s).toInt(), 1); // keyShared only
        QCOMPARE(counts.value(u"unproved_account_rows"_s).toInt(), 3); // keyOrd rec+lst, keyCol winner
        QCOMPARE(counts.value(u"mahaf_account_listings_linked"_s).toInt(), 0);
        QCOMPARE(counts.value(u"skipped_unmapped"_s).toInt(), 1); // recWrongSvc (service_mismatch)

        const auto beforeSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));
        QVERIFY2(beforeSnap.ok(), beforeSnap.error.c_str());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());
        assertNoPreExistingRowMutated(beforeSnap, snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath())));

        // Neither keyOrd nor keyCol nor keyMahaf promoted to scope=0; only keyShared promoted.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='12345678901'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='12345678901'"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='23456789012'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='23456789012'"), qint64(1));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='34567890123'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='45678901234'"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND service='qobuz' AND opaque_key='45678901234'"), qint64(1));

        const auto store = domain::CoreStore::open(*pair.corePath);
        QVERIFY(store);
        const auto canonOrd = store->canonical(domain::AliasRelation::SameAs, recOrdYtm);
        QVERIFY(canonOrd && canonOrd->members.size() == 1);
        const auto canonMahaf = store->canonical(domain::AliasRelation::SameAs, lstMahafQob);
        QVERIFY(canonMahaf && canonMahaf->members.size() == 1);
        const auto canonWrongSvc = store->canonical(domain::AliasRelation::SameAs, recWrongSvc);
        QVERIFY(canonWrongSvc && canonWrongSvc->members.size() == 1);
        const auto canonShared = store->canonical(domain::AliasRelation::SameAs, recSharedYtm);
        QVERIFY(canonShared && std::ranges::binary_search(canonShared->members, recSharedYt));
    }

    void overlappingGroupsRespectStandingNegativeSameAs()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(extDir, u"example.unreg"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240290000LL;

        // (1) Two proved playable groups (vidA, vidC) sharing recShared with rejected same-as(recA_old, recC_old).
        const std::string vidA = "XGrpA000001";
        const std::string vidC = "XGrpC000002";
        const std::string recA_old = md::TypeId::mint("recording").format();
        const std::string lstA_old = md::TypeId::mint("listing").format();
        const std::string lstA_pub = md::TypeId::mint("listing").format();
        const std::string recShared = md::TypeId::mint("recording").format();
        const std::string recC_old = md::TypeId::mint("recording").format();
        const std::string lstC_old = md::TypeId::mint("listing").format();
        const std::string lstC_pub = md::TypeId::mint("listing").format();

        // (2) Unproved v29 recording collision overlapping a proved playable group across a retracted same-as.
        const std::string keyV29 = "unreg-xgrp-1";
        const std::string vidV29Bridge = "XGrpB000003";
        const std::string recV29_a = md::TypeId::mint("recording").format();
        const std::string recV29_shared = md::TypeId::mint("recording").format();
        const std::string recB_old = md::TypeId::mint("recording").format();
        const std::string lstB_old = md::TypeId::mint("listing").format();
        const std::string lstB_pub = md::TypeId::mint("listing").format();

        // (3) Overlapping listing groups (v29 listing collision + proved playable group) across disputed same-as.
        const std::string keyLstCol = "unreg-lst-xgrp";
        const std::string vidLstBridge = "XGrpL000004";
        const std::string recLstBridge = md::TypeId::mint("recording").format();
        const std::string lstCol_a = md::TypeId::mint("listing").format();
        const std::string lstCol_bridge = md::TypeId::mint("listing").format();
        const std::string lstL_pub = md::TypeId::mint("listing").format();

        // (4) Overlapping non-listing release groups sharing relShared across rejected same-as(relOld1, relOld2).
        const std::string relKey1 = "MPREb_xgrp0000001";
        const std::string relKey2 = "MPREb_xgrp0000002";
        const std::string relOld1 = md::TypeId::mint("release").format();
        const std::string relOld2 = md::TypeId::mint("release").format();
        const std::string relShared = md::TypeId::mint("release").format();

        // (5) Disjoint valid playable group (vidOk) that MUST still convert cleanly.
        const std::string vidOk = "XGrpOk00005";
        const std::string recOk_old = md::TypeId::mint("recording").format();
        const std::string lstOk_old = md::TypeId::mint("listing").format();
        const std::string recOk_pub = md::TypeId::mint("recording").format();
        const std::string lstOk_pub = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recA_old, recShared, recC_old, recV29_a, recV29_shared, recB_old,
                                  recLstBridge, recOk_old, recOk_pub})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            for (const auto &rel : {relOld1, relOld2, relShared})
                batch.records.push_back({md::RecordKind::Release, encodeAnchor(rel)});

            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA_old, "org.muzaiten.ytm", vidA, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA_pub, "youtube", vidA, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstC_old, "org.muzaiten.ytm", vidC, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstC_pub, "youtube-music", vidC, "public")});

            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB_old, "org.muzaiten.ytm", vidV29Bridge, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB_pub, "youtube-music", vidV29Bridge, "public")});

            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstCol_a, "example.unreg", keyLstCol, "account", "example.unreg/conn-1/item/track")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstCol_bridge, "org.muzaiten.ytm", vidLstBridge, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstL_pub, "youtube-music", vidLstBridge, "public")});

            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOk_old, "org.muzaiten.ytm", vidOk, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOk_pub, "youtube-music", vidOk, "public")});

            auto addLo = [&](std::string_view l, std::string_view r) {
                batch.records.push_back({md::RecordKind::Link,
                    encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, l, "listing-of", r, "accepted")});
            };
            addLo(lstA_old, recA_old);
            addLo(lstA_pub, recShared);
            addLo(lstC_old, recC_old);
            addLo(lstC_pub, recShared);
            addLo(lstB_old, recB_old);
            addLo(lstB_pub, recV29_shared);
            addLo(lstCol_bridge, recLstBridge);
            addLo(lstL_pub, recLstBridge);
            addLo(lstOk_old, recOk_old);
            addLo(lstOk_pub, recOk_pub);

            // Public release proofs sharing relShared for both relKey1 and relKey2.
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), relShared, pair.writerOrigin,
                    nowMs, "youtube-music", "album", relKey1, {}, "title", "Shared Album 1")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), relShared, pair.writerOrigin,
                    nowMs + 1, "youtube-music", "album", relKey2, {}, "title", "Shared Album 2")});

            // Standing negative same-as heads on opposite ends of each overlapping pair.
            auto addNeg = [&](const std::string &a, const std::string &b, std::string_view state) {
                batch.records.push_back({md::RecordKind::Link,
                    encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs,
                        std::min(a, b), "same-as", std::max(a, b), state)});
            };
            addNeg(recA_old, recC_old, "rejected");
            addNeg(recV29_a, recB_old, "retracted");
            addNeg(lstCol_a, lstL_pub, "disputed");
            addNeg(relOld1, relOld2, "rejected");

            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-xgrp", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','recording','%5');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','listing','%6');"
            "INSERT INTO ops_observation_identity_v29 VALUES('example.unreg','conn-1','example.unreg','item','%7',0,'recording','%8');"
            "INSERT INTO ops_observation_identity_v29 VALUES('example.unreg','conn-1','example.unreg','item','%7',1,'recording','%9');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%10','recording','%11');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%10','listing','%12');"
            "INSERT INTO ops_observation_identity_v29 VALUES('example.unreg','conn-1','example.unreg','item','%13',0,'listing','%14');"
            "INSERT INTO ops_observation_identity_v29 VALUES('example.unreg','conn-1','example.unreg','item','%13',1,'listing','%15');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%16','listing','%15');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','album','%17','release','%18');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','album','%19','release','%20');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%21','recording','%22');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%21','listing','%23');")
            .arg(QString::fromStdString(vidA), QString::fromStdString(recA_old), QString::fromStdString(lstA_old))
            .arg(QString::fromStdString(vidC), QString::fromStdString(recC_old), QString::fromStdString(lstC_old))
            .arg(QString::fromStdString(keyV29), QString::fromStdString(recV29_a), QString::fromStdString(recV29_shared))
            .arg(QString::fromStdString(vidV29Bridge), QString::fromStdString(recB_old), QString::fromStdString(lstB_old))
            .arg(QString::fromStdString(keyLstCol), QString::fromStdString(lstCol_a), QString::fromStdString(lstCol_bridge))
            .arg(QString::fromStdString(vidLstBridge), QString::fromStdString(relKey1), QString::fromStdString(relOld1))
            .arg(QString::fromStdString(relKey2), QString::fromStdString(relOld2))
            .arg(QString::fromStdString(vidOk), QString::fromStdString(recOk_old), QString::fromStdString(lstOk_old)));

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const auto counts = dry.json.value(u"counts"_s).toObject();
        QCOMPARE(counts.value(u"anomalies"_s).toInt(), 8); // 4 overlapping pairs = 8 skipped groups
        QCOMPARE(counts.value(u"recordings_preserved"_s).toInt(), 1); // vidOk only
        QCOMPARE(counts.value(u"releases_remapped"_s).toInt(), 0);
        QCOMPARE(counts.value(u"collision_groups_resolved"_s).toInt(), 0);

        const auto beforeSnap = snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath()));
        QVERIFY2(beforeSnap.ok(), beforeSnap.error.c_str());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());
        assertNoPreExistingRowMutated(beforeSnap, snapshotCoreImmutableTables(dbFile, QString::fromStdString(pair.historyPath->filePath())));

        // All 8 overlapping groups remain untouched; vidOk converted cleanly.
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key IN ('XGrpA000001','XGrpC000002')"), qint64(4));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='XGrpB000003'"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='unreg-xgrp-1'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='XGrpL000004'"), qint64(1));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='unreg-lst-xgrp'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key IN ('MPREb_xgrp0000001','MPREb_xgrp0000002')"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 AND opaque_key='XGrpOk00005'"), qint64(2));

        const auto store = domain::CoreStore::open(*pair.corePath);
        QVERIFY(store);
        const auto canonA = store->canonical(domain::AliasRelation::SameAs, recA_old);
        QVERIFY(canonA && canonA->members.size() == 1);
        const auto canonB = store->canonical(domain::AliasRelation::SameAs, recB_old);
        QVERIFY(canonB && canonB->members.size() == 1);
        const auto canonLst = store->canonical(domain::AliasRelation::SameAs, lstCol_bridge);
        QVERIFY(canonLst && canonLst->members.size() == 1);
        const auto canonRel = store->canonical(domain::AliasRelation::SameAs, relOld1);
        QVERIFY(canonRel && canonRel->members.size() == 1);
        const auto canonOk = store->canonical(domain::AliasRelation::SameAs, recOk_old);
        QVERIFY(canonOk && std::ranges::binary_search(canonOk->members, recOk_pub));
    }

    void immutabilitySnapshotCoversAnonymousRecordsHistoryAndQueryErrors()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const std::int64_t nowMs = 1796240310000LL;
        const std::string recA = md::TypeId::mint("recording").format();
        const std::string recB = md::TypeId::mint("recording").format();
        const std::string lstA = md::TypeId::mint("listing").format();
        const std::string lstB = md::TypeId::mint("listing").format();

        auto encodeAnonExt = [](std::string_view aboutId, std::string_view tag) {
            auto m = md::object();
            md::setMember(m, "kind", md::stringValue("org.muzaiten.test-anon/1"));
            md::setMember(m, "class", md::stringValue("private"));
            md::Value::Array about;
            about.push_back(md::stringValue(aboutId));
            md::setMember(m, "about", md::Value{std::move(about)});
            auto val = md::object();
            md::setMember(val, "tag", md::stringValue(tag));
            md::setMember(m, "value", std::move(val));
            return md::encodeRecord(m);
        };

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recA)});
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recB)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA, "youtube-music", "AnonKey0001", "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB, "youtube-music", "AnonKey0002", "public")});
            // Two distinct anonymous ext records (both have identity.public_id IS NULL).
            batch.records.push_back({md::RecordKind::Ext, encodeAnonExt(recA, "anon-first")});
            batch.records.push_back({md::RecordKind::Ext, encodeAnonExt(recB, "anon-second")});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-immut", std::move(batch), {}}))
                return false;

            // History listen (also creates non-listen history_lineage record in history_record).
            if (!IsolatedPair::submitListenSync(owner, this, domain::ListenCommand{
                    md::TypeId::mint("listen").format(), recA, encodeEventTimeMs(nowMs), {}}))
                return false;

            // Playlist occurrence with both recording_rid and bound_to_rid populated.
            domain::CreatePlaylist pl;
            pl.name = "Immut Playlist";
            auto occ = md::object();
            md::setMember(occ, "status", md::stringValue("resolved"));
            md::setMember(occ, "recording", md::stringValue(recA));
            md::setMember(occ, "bound_to", md::stringValue(lstA));
            auto disp = md::object();
            md::setMember(disp, "title", md::stringValue("Song"));
            md::setMember(occ, "display", std::move(disp));
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occ)});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-immut-pl", domain::PlaylistCommand{pl}, {}});
        }));

        const QString coreDb = QString::fromStdString(pair.corePath->filePath());
        const QString histDb = QString::fromStdString(pair.historyPath->filePath());

        // Confirm 2 anonymous records exist with NULL public_id and History has non-listen history_record rows.
        QCOMPARE(queryInt(coreDb, "SELECT count(*) FROM ext x JOIN identity i ON i.rid=x.rid WHERE i.public_id IS NULL"), qint64(2));
        QVERIFY(queryInt(histDb, "SELECT count(*) FROM history_record WHERE kind<>'listen'") >= 1);

        const auto baseline = snapshotCoreImmutableTables(coreDb, histDb);
        QVERIFY2(baseline.ok(), baseline.error.c_str());

        // 1. Query error or missing DB MUST fail loudly instead of silently skipping.
        {
            RawTableSnapshot badSql;
            dumpImmutableQuery(badSql, coreDb, "bad.query", "SELECT nonexistent_col FROM nonexistent_table", 1);
            QVERIFY(!badSql.ok());
            const auto badPath = snapshotCoreImmutableTables(pair.root.filePath(u"does-not-exist.sqlite"_s), histDb);
            QVERIFY(!badPath.ok());
        }

        // 2. Mutating the SECOND anonymous ext record body MUST be caught (distinct rid keys, no NULL collapse).
        {
            const QString copyCore = pair.root.filePath(u"core-mut-anon.sqlite"_s);
            runSql(coreDb, u"PRAGMA wal_checkpoint(TRUNCATE);"_s);
            QVERIFY(QFile::copy(coreDb, copyCore));
            runSql(copyCore, u"UPDATE record SET body=X'A0' WHERE rid=(SELECT max(x.rid) FROM ext x JOIN identity i ON i.rid=x.rid WHERE i.public_id IS NULL);"_s);
            const auto after = snapshotCoreImmutableTables(copyCore, histDb);
            QVERIFY2(after.ok(), after.error.c_str());
            const auto diff = findPreExistingRowMutation(baseline, after);
            QVERIFY2(diff.has_value(), "Expected mutation on second anonymous ext record to be caught");
            QVERIFY(diff->find("core.record:") != std::string::npos);
        }

        // 3. Mutating a non-listen history_record body (history_lineage) MUST be caught.
        {
            const QString copyHist = pair.root.filePath(u"hist-mut-lineage.sqlite"_s);
            runSql(histDb, u"PRAGMA wal_checkpoint(TRUNCATE);"_s);
            QVERIFY(QFile::copy(histDb, copyHist));
            runSql(copyHist, u"UPDATE history_record SET body=X'A0' WHERE kind<>'listen';"_s);
            const auto after = snapshotCoreImmutableTables(coreDb, copyHist);
            QVERIFY2(after.ok(), after.error.c_str());
            const auto diff = findPreExistingRowMutation(baseline, after);
            QVERIFY2(diff.has_value(), "Expected mutation on non-listen history_record to be caught");
            QVERIFY(diff->find("history.record:") != std::string::npos);
        }

        // 4. Mutating occurrence.bound_to_rid or occurrence.recording_rid MUST be caught.
        {
            const QString copyCore = pair.root.filePath(u"core-mut-bound.sqlite"_s);
            QVERIFY(QFile::copy(coreDb, copyCore));
            runSql(copyCore, QStringLiteral(
                "UPDATE occurrence SET bound_to_rid=(SELECT rid FROM identity WHERE public_id='%1');")
                .arg(QString::fromStdString(lstB)));
            const auto after = snapshotCoreImmutableTables(copyCore, histDb);
            QVERIFY2(after.ok(), after.error.c_str());
            const auto diff = findPreExistingRowMutation(baseline, after);
            QVERIFY2(diff.has_value(), "Expected mutation on occurrence.bound_to_rid to be caught");
            QVERIFY(diff->find("core.occurrence:") != std::string::npos);
        }
        {
            const QString copyCore = pair.root.filePath(u"core-mut-rec.sqlite"_s);
            QVERIFY(QFile::copy(coreDb, copyCore));
            runSql(copyCore, QStringLiteral(
                "UPDATE occurrence SET recording_rid=(SELECT rid FROM identity WHERE public_id='%1');")
                .arg(QString::fromStdString(recB)));
            const auto after = snapshotCoreImmutableTables(copyCore, histDb);
            QVERIFY2(after.ok(), after.error.c_str());
            const auto diff = findPreExistingRowMutation(baseline, after);
            QVERIFY2(diff.has_value(), "Expected mutation on occurrence.recording_rid to be caught");
            QVERIFY(diff->find("core.occurrence:") != std::string::npos);
        }
    }

    void pairConflictsPreserveLegacyAndClearLiveConflicts()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::int64_t nowMs = 1796240300000LL;
        // (a) Annotated legacy media + annotated connection-scoped recording + public proof.
        const std::string key1 = "Conf1000001";
        const std::string rec1_media = md::TypeId::mint("recording").format();
        const std::string lst1_media = md::TypeId::mint("listing").format();
        const std::string rec1_conn = md::TypeId::mint("recording").format();
        const std::string lst1_conn = md::TypeId::mint("listing").format();
        const std::string rec1_pub = md::TypeId::mint("recording").format();
        const std::string lst1_pub = md::TypeId::mint("listing").format();

        // (b) Annotated legacy media + annotated @extension + public proof.
        const std::string key2 = "Conf2000002";
        const std::string rec2_media = md::TypeId::mint("recording").format();
        const std::string lst2_media = md::TypeId::mint("listing").format();
        const std::string rec2_ext = md::TypeId::mint("recording").format();
        const std::string lst2_ext = md::TypeId::mint("listing").format();
        const std::string rec2_pub = md::TypeId::mint("recording").format();
        const std::string lst2_pub = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {rec1_media, rec1_conn, rec1_pub, rec2_media, rec2_ext, rec2_pub})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst1_media, "org.muzaiten.ytm", key1, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst1_conn, "youtube-music", key1, "account", "org.muzaiten.ytm/conn-a/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst1_pub, "youtube-music", key1, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst2_media, "org.muzaiten.ytm", key2, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst2_ext, "youtube-music", key2, "account", "org.muzaiten.ytm/@extension/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lst2_pub, "youtube-music", key2, "public")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lst1_pub, "listing-of", rec1_pub, "accepted")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lst2_pub, "listing-of", rec2_pub, "accepted")});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-pc", std::move(batch), {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, rec1_media, nowMs, domain::RatingEdit{100U}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, rec1_conn, nowMs + 1, domain::RatingEdit{60U}}, {}}))
                return false;
            if (!IsolatedPair::submitListenSync(owner, this, domain::ListenCommand{
                    md::TypeId::mint("listen").format(), rec1_conn, encodeEventTimeMs(nowMs + 2), {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, rec2_media, nowMs + 3, domain::PreferenceEdit{domain::Preference::Like}}, {}}))
                return false;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{md::TypeId::mint("edit").format(),
                    domain::EditAnnotation{pair.listenerId, rec2_ext, nowMs + 4, domain::RatingEdit{80U}}, {}}))
                return false;
            return true;
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube','video','%1','recording','%4');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube-music','video','%1','listing','%5');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube','video','%1','recording','%6');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube-music','video','%1','listing','%7');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%8','recording','%9');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%8','listing','%10');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','@extension','youtube','video','%8','recording','%11');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','@extension','youtube-music','video','%8','listing','%12');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube','video','%8','recording','%13');"
            "INSERT INTO ops_observation_identity VALUES(0,'','','youtube-music','video','%8','listing','%14');")
            .arg(QString::fromStdString(key1), QString::fromStdString(rec1_media), QString::fromStdString(lst1_media))
            .arg(QString::fromStdString(rec1_conn), QString::fromStdString(lst1_conn), QString::fromStdString(rec1_pub), QString::fromStdString(lst1_pub))
            .arg(QString::fromStdString(key2), QString::fromStdString(rec2_media), QString::fromStdString(lst2_media))
            .arg(QString::fromStdString(rec2_ext), QString::fromStdString(lst2_ext), QString::fromStdString(rec2_pub), QString::fromStdString(lst2_pub)));

        // Build routing table and confirm live ObservationLookup reports pairConflict BEFORE conversion.
        ExtensionRouteEntry entry;
        entry.id = u"org.muzaiten.ytm"_s;
        entry.name = u"YTM"_s;
        entry.valid = true;
        entry.enabled = true;
        entry.declaresMediaResolve = true;
        entry.grantedMediaResolve = true;
        entry.usesConnections = true;
        entry.services = {u"youtube-music"_s, u"youtube"_s};
        entry.serviceItems = {
            {u"recording"_s, u"youtube"_s, u"video"_s, true},
            {u"release"_s, u"youtube-music"_s, u"album"_s, std::nullopt},
            {u"artist"_s, u"youtube"_s, u"channel"_s, std::nullopt},
        };
        entry.activeConnectionId = u"conn-a"_s;
        entry.activeAccountId = u"acct-a"_s;
        entry.activeAccountConnectionIds = {u"conn-a"_s};
        entry.connectedAccountIds = {u"acct-a"_s};
        const auto routing = ServiceRoutingTable::build({entry});

        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto before1 = resolveExtensionObservation(*store, *routing,
                MediaRef{u"org.muzaiten.ytm"_s, QString::fromStdString(key1)}, u"conn-a"_s);
            QVERIFY(before1.found());
            QVERIFY(before1.pairConflict);
            QCOMPARE(before1.recordingId, rec1_media);
        }

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        QCOMPARE(dry.json.value(u"counts"_s).toObject().value(u"observation_pair_conflict"_s).toInt(), 2);
        QCOMPARE(dry.json.value(u"pair_conflicts"_s).toArray().size(), 2);

        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.stderrBytes.constData());

        // Verify annotated legacy media recording won kept coordinate, ratings/listens survived, and 0 live conflicts remain.
        const auto store = domain::CoreStore::open(*pair.corePath);
        QVERIFY(store);
        const auto coord1 = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::publicCoordinate(
            {u"youtube"_s, u"video"_s, QString::fromStdString(key1)}, md::RecordKind::Recording));
        QVERIFY(coord1 && *coord1 == std::optional<std::string>(rec1_media));
        const auto coord2 = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::publicCoordinate(
            {u"youtube"_s, u"video"_s, QString::fromStdString(key2)}, md::RecordKind::Recording));
        QVERIFY(coord2 && *coord2 == std::optional<std::string>(rec2_media));

        const auto after1 = resolveExtensionObservation(*store, *routing,
            MediaRef{u"org.muzaiten.ytm"_s, QString::fromStdString(key1)}, {});
        QVERIFY(after1.found());
        QCOMPARE(after1.scope, std::optional<ExtensionCatalogue::ObservationScope>(ExtensionCatalogue::ObservationScope::Public));
        // The active coordinate names the chosen survivor. Listing reads
        // return the canonical representative of its accepted aliases.
        const auto group1 = store->canonical(domain::AliasRelation::SameAs, rec1_media);
        QVERIFY(group1);
        QCOMPARE(after1.recordingId, group1->canonical);
        QCOMPARE(after1.pairConflict, false);

        const auto after2 = resolveExtensionObservation(*store, *routing,
            MediaRef{u"org.muzaiten.ytm"_s, QString::fromStdString(key2)}, {});
        QVERIFY(after2.found());
        QCOMPARE(after2.scope, std::optional<ExtensionCatalogue::ObservationScope>(ExtensionCatalogue::ObservationScope::Public));
        const auto group2 = store->canonical(domain::AliasRelation::SameAs, rec2_media);
        QVERIFY(group2);
        QCOMPARE(after2.recordingId, group2->canonical);
        QCOMPARE(after2.pairConflict, false);

        // Both concurrent ratings/preferences and history_listen survive via same-as.
        const auto listened1 = store->hasPairedHistoryListen(rec1_media);
        QVERIFY(listened1 && *listened1);
        const auto pv2 = store->personalViews(pair.listenerId, std::array{rec2_media});
        QVERIFY(pv2 && pv2->size() == 1);
        QCOMPARE(pv2->front().active.score, std::optional<unsigned>(80U));
        QCOMPARE(pv2->front().preference.value, std::optional<domain::Preference>(domain::Preference::Like));
    }

    void extensionOwnerAndAbsentManifestControls()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString fullDir = pair.root.filePath(u"manifests-full"_s);
        QVERIFY(writeManifest(fullDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(fullDir, u"example.unreg"_s, QJsonObject{
            {u"services"_s, QJsonArray{u"example-unreg"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"example-unreg"_s}, {u"item"_s, u"track"_s}, {u"playable"_s, true}}},
            }},
        }));

        const QString noSvcDir = pair.root.filePath(u"manifests-nosvc"_s);
        QVERIFY(writeManifest(noSvcDir, u"org.muzaiten.ytm"_s, QJsonObject{}));
        QVERIFY(writeManifest(noSvcDir, u"example.unreg"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240400000LL;
        const std::string keyPub = "ExtOwn00001";
        const std::string recExt = md::TypeId::mint("recording").format();
        const std::string lstExt = md::TypeId::mint("listing").format();
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPub = md::TypeId::mint("listing").format();
        const std::string recUnreg = md::TypeId::mint("recording").format();
        const std::string lstUnreg = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recExt, recPub, recUnreg})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstExt, "youtube-music", keyPub, "account", "org.muzaiten.ytm/@extension/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPub, "youtube-music", keyPub, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstUnreg, "example-unreg", "unreg-1", "account", "example.unreg/@extension/track/recording")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPub, "listing-of", recPub, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-extown", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','@extension','youtube','video','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','@extension','youtube-music','video','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.unreg','@extension','example-unreg','track','unreg-1','recording','%4');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.unreg','@extension','example-unreg','track','unreg-1','listing','%5');")
            .arg(QString::fromStdString(keyPub), QString::fromStdString(recExt), QString::fromStdString(lstExt))
            .arg(QString::fromStdString(recUnreg), QString::fromStdString(lstUnreg)));

        // Manifest omitting services skips cleanly with 0 planned actions and 0 mutations.
        const auto dryNoSvc = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, noSvcDir});
        QVERIFY2(dryNoSvc.exitCode == 0, dryNoSvc.diag().constData());
        QCOMPARE(dryNoSvc.json.value(u"planned_actions"_s).toInt(), 0);
        QCOMPARE(dryNoSvc.json.value(u"counts"_s).toObject().value(u"skipped_unmapped"_s).toInt(), 4);

        // Full manifest promotes proved @extension on registered service and leaves unregistered @extension untouched.
        const auto dryFull = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, fullDir});
        QVERIFY2(dryFull.exitCode == 0, dryFull.stderrBytes.constData());
        QCOMPARE(dryFull.json.value(u"counts"_s).toObject().value(u"extension_owner_rows_promoted"_s).toInt(), 2);
        QCOMPARE(dryFull.json.value(u"counts"_s).toObject().value(u"skipped_unmapped"_s).toInt(), 2);

        const auto applyFull = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dryFull.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, fullDir});
        QVERIFY2(applyFull.exitCode == 0, applyFull.stderrBytes.constData());
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND extension='org.muzaiten.ytm' AND account='@extension'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND extension='example.unreg' AND account='@extension'"), qint64(2));
    }

    // Covers dry-run byte identity, Busy lease refusal, StaleRevision digest mismatch, pre-v30
    // MigrationRequired refusal without mutation, standing rejected same-as anomaly skip,
    // idempotent repeat dry-run/apply, and atomic chunking of >8,192 newly emitted records
    // (exceeding CatalogueBatch::maxRecords, which may take >1 s on heavy host load).
    void safetyAtomicityChunkingAndIdempotency()
    {
        // Part 1: Dry-run byte identity, Busy, StaleRevision, standing rejected same-as anomaly, idempotency.
        {
            IsolatedPair pair;
            QVERIFY(pair.init(this));

            const QString extDir = pair.root.filePath(u"manifests"_s);
            QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

            const std::int64_t nowMs = 1796240500000LL;
            const std::string keyOk = "SafeOk00001";
            const std::string recOkOld = md::TypeId::mint("recording").format();
            const std::string lstOkOld = md::TypeId::mint("listing").format();
            const std::string recOkPub = md::TypeId::mint("recording").format();
            const std::string lstOkPub = md::TypeId::mint("listing").format();

            const std::string keyRej = "SafeRej0002";
            const std::string recRejOld = md::TypeId::mint("recording").format();
            const std::string lstRejOld = md::TypeId::mint("listing").format();
            const std::string recRejPub = md::TypeId::mint("recording").format();
            const std::string lstRejPub = md::TypeId::mint("listing").format();

            QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
                domain::AdmitCatalogue batch;
                batch.origin = pair.writerOrigin;
                for (const auto &r : {recOkOld, recOkPub, recRejOld, recRejPub})
                    batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
                batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOkOld, "org.muzaiten.ytm", keyOk, "account", "org.muzaiten.ytm/media/recording/recording")});
                batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOkPub, "youtube-music", keyOk, "public")});
                batch.records.push_back({md::RecordKind::Listing, encodeListing(lstRejOld, "org.muzaiten.ytm", keyRej, "account", "org.muzaiten.ytm/media/recording/recording")});
                batch.records.push_back({md::RecordKind::Listing, encodeListing(lstRejPub, "youtube-music", keyRej, "public")});
                batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstOkPub, "listing-of", recOkPub, "accepted")});
                batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstRejPub, "listing-of", recRejPub, "accepted")});
                // Standing rejected same-as head on keyRej: must NEVER be overridden, reported in anomalies, must NOT block keyOk.
                const std::string lo = std::min(recRejOld, recRejPub);
                const std::string hi = std::max(recRejOld, recRejPub);
                batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lo, "same-as", hi, "rejected")});
                return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-safe", std::move(batch), {}});
            }));

            const QString dbFile = QString::fromStdString(pair.corePath->filePath());
            runSql(dbFile, QStringLiteral(
                "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
                "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
                "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','recording','%5');"
                "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%4','listing','%6');"
                "PRAGMA wal_checkpoint(TRUNCATE);")
                .arg(QString::fromStdString(keyOk), QString::fromStdString(recOkOld), QString::fromStdString(lstOkOld))
                .arg(QString::fromStdString(keyRej), QString::fromStdString(recRejOld), QString::fromStdString(lstRejOld)));

            const QString lockPath = QFileInfo(dbFile).dir().absoluteFilePath(
                QStringLiteral("../%1.lock").arg(QString::fromStdString(pair.generation.text())));
            QFile::remove(lockPath);

            // Capture hashes of Core/History/WAL/SHM before dry-run.
            const QString histFile = QString::fromStdString(pair.historyPath->filePath());
            const QStringList storeFiles{dbFile, dbFile + u"-wal"_s, dbFile + u"-shm"_s,
                                         histFile, histFile + u"-wal"_s, histFile + u"-shm"_s};
            QMap<QString, QByteArray> hashesBefore;
            for (const auto &p : storeFiles) hashesBefore.insert(p, sha256File(p));

            const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QVERIFY2(dry.exitCode == 0, dry.diag().constData());
            QVERIFY(!QFileInfo::exists(lockPath));
            for (const auto &p : storeFiles) QCOMPARE(sha256File(p), hashesBefore.value(p));

            // Confirm standing rejected same-as reported as anomaly while keyOk is planned.
            QCOMPARE(dry.json.value(u"counts"_s).toObject().value(u"anomalies"_s).toInt(), 1);
            QCOMPARE(dry.json.value(u"anomalies"_s).toArray().first().toObject().value(u"code"_s).toString(),
                u"standing_negative_same_as"_s);
            QCOMPARE(dry.json.value(u"counts"_s).toObject().value(u"recordings_preserved"_s).toInt(), 1);
            const QString digest = dry.json.value(u"plan_digest"_s).toString();
            QVERIFY(domain::isValidConversionDigest(digest.toStdString()));

            // Human-readable table mode works and stays read-only with no em-dashes.
            const auto dryTable = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QVERIFY2(dryTable.exitCode == 0, dryTable.diag().constData());
            QVERIFY(dryTable.stdoutBytes.contains(digest.toUtf8()));
            QVERIFY(!dryTable.stdoutBytes.contains("\xe2\x80\x94"));
            for (const auto &p : storeFiles) QCOMPARE(sha256File(p), hashesBefore.value(p));

            // Omitting History must never turn listen evidence into an empty signal.
            const QString parkedHistory = histFile + u".held"_s;
            QVERIFY(QFile::rename(histFile, parkedHistory));
            const auto incomplete = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QVERIFY(QFile::rename(parkedHistory, histFile));
            QVERIFY(incomplete.exitCode != 0);
            QVERIFY(!incomplete.json.contains(u"plan_digest"_s));
            for (const auto &p : storeFiles) QCOMPARE(sha256File(p), hashesBefore.value(p));

            // Digest mismatch -> exit 2 + StaleRevision.
            const QString badDigest(64, QLatin1Char('0'));
            const auto mismatch = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
                 u"--apply"_s, u"--confirm-digest"_s, badDigest, u"--extensions-path"_s, extDir});
            QCOMPARE(mismatch.exitCode, 2);
            QCOMPARE(mismatch.json.value(u"code"_s).toString(), u"StaleRevision"_s);

            // Live DomainCoordinator holding lease -> dry-run flags live_instance_detected, apply refuses with Busy (exit 2).
            QVERIFY(pair.withOwner([&](domain::DomainCoordinator &) {
                const auto liveDry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                    {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
                if (liveDry.exitCode != 0 || !liveDry.json.value(u"live_instance_detected"_s).toBool()) return false;
                const auto liveApply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                    {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
                     u"--apply"_s, u"--confirm-digest"_s, digest, u"--extensions-path"_s, extDir});
                return liveApply.exitCode == 2 && liveApply.json.value(u"code"_s).toString() == u"Busy"_s;
            }));

            // Apply with confirmed digest succeeds (skipping anomalous keyRej, converting keyOk).
            const auto apply1 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
                 u"--apply"_s, u"--confirm-digest"_s, digest, u"--extensions-path"_s, extDir});
            QVERIFY2(apply1.exitCode == 0, apply1.stderrBytes.constData());
            QCOMPARE(apply1.json.value(u"changed"_s).toBool(), true);
            QCOMPARE(apply1.json.value(u"replayed"_s).toBool(), false);
            QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='SafeOk00001'"), qint64(0));
            QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1 AND opaque_key='SafeRej0002'"), qint64(2));

            // Second dry-run reports planned_actions == 0, already_converted == true, sentinel listed.
            const auto dry2 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QVERIFY2(dry2.exitCode == 0, dry2.stderrBytes.constData());
            QCOMPARE(dry2.json.value(u"planned_actions"_s).toInt(), 0);
            QCOMPARE(dry2.json.value(u"already_converted"_s).toBool(), true);
            QVERIFY(dry2.json.value(u"applied_sentinels"_s).toArray().contains(
                QStringLiteral("s1-identity-conversion/1:") + digest));

            // Repeat apply with original digest returns replayed: true, changed: false.
            const auto apply2 = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
                 u"--apply"_s, u"--confirm-digest"_s, digest, u"--extensions-path"_s, extDir});
            QVERIFY2(apply2.exitCode == 0, apply2.stderrBytes.constData());
            QCOMPARE(apply2.json.value(u"replayed"_s).toBool(), true);
            QCOMPARE(apply2.json.value(u"changed"_s).toBool(), false);
        }

        // Part 2: Pre-v30 store refused in BOTH --dry-run and --apply with MigrationRequired (exit 2) and zero mutation.
        {
            IsolatedPair pair;
            QVERIFY(pair.init(this));
            const QString extDir = pair.root.filePath(u"manifests"_s);
            QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

            const QString dbFile = QString::fromStdString(pair.corePath->filePath());
            runSql(dbFile, QStringLiteral(
                "DROP TABLE IF EXISTS ops_retired_listing_owner;"
                "DROP TABLE IF EXISTS ops_observation_identity_conversion;"
                "DROP TABLE IF EXISTS ops_observation_identity_v29_retired;"
                "DROP TABLE IF EXISTS ops_artwork_index;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_ins;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_upd;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_capture_del;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_ins;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_upd;"
                "DROP TRIGGER IF EXISTS ops_file_summary_pending_summary_del;"
                "DROP TABLE IF EXISTS ops_file_summary_pending;"
                "DROP TABLE ops_observation_identity;"
                "DROP TABLE ops_observation_identity_v29;"
                "DROP TABLE ops_local_credit_artist;"
                "DELETE FROM ops_portable_listing_key WHERE instance='';"
                "%1;"
                "PRAGMA user_version = 29;"
                "PRAGMA wal_checkpoint(TRUNCATE);")
                .arg(QString::fromUtf8(domain::detail::observationSchema[0])));

            const QByteArray hashBefore = sha256File(dbFile);
            const auto preDry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QCOMPARE(preDry.exitCode, 2);
            QCOMPARE(preDry.json.value(u"code"_s).toString(), u"MigrationRequired"_s);
            QCOMPARE(sha256File(dbFile), hashBefore);

            const QString dummyDigest(64, QLatin1Char('a'));
            const auto preApply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
                 u"--apply"_s, u"--confirm-digest"_s, dummyDigest, u"--extensions-path"_s, extDir});
            QCOMPARE(preApply.exitCode, 2);
            QCOMPARE(preApply.json.value(u"code"_s).toString(), u"MigrationRequired"_s);
            QCOMPARE(sha256File(dbFile), hashBefore);
            QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(29));
        }

        // Part 3: Chunked batch (> 8,192 newly emitted records) commits atomically in one transaction.
        {
            IsolatedPair pair;
            QVERIFY(pair.init(this));
            const std::int64_t nowMs = 1796240600000LL;
            // 1,750 videos * 5 emitted records (1 minted listing + 1 listing-of + 1 identified-by + 1 rec same-as + 1 lst same-as)
            // = 8,750 newly emitted records (> CatalogueBatch::maxRecords == 8,192), spanning 3 chunks in one transaction.
            constexpr int kVideos = 1750;
            struct VidSeed {
                std::string key, recOld, lstOld, recPub, lstPubYt;
            };
            std::vector<VidSeed> seeds;
            seeds.reserve(kVideos);
            for (int i = 0; i < kVideos; ++i) {
                char buf[16];
                std::snprintf(buf, sizeof buf, "Chnk%07d", i);
                seeds.push_back({
                    buf,
                    md::TypeId::mint("recording").format(),
                    md::TypeId::mint("listing").format(),
                    md::TypeId::mint("recording").format(),
                    md::TypeId::mint("listing").format(),
                });
            }

            QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
                // Seed in chunks of 400 videos (2,000 records per batch) to stay below CatalogueBatch::maxRecords during setup.
                for (int start = 0; start < kVideos; start += 400) {
                    domain::AdmitCatalogue batch;
                    batch.origin = pair.writerOrigin;
                    const int end = std::min(kVideos, start + 400);
                    for (int i = start; i < end; ++i) {
                        const auto &s = seeds[static_cast<std::size_t>(i)];
                        batch.records.push_back({md::RecordKind::Recording, encodeAnchor(s.recOld)});
                        batch.records.push_back({md::RecordKind::Recording, encodeAnchor(s.recPub)});
                        batch.records.push_back({md::RecordKind::Listing, encodeListing(s.lstOld, "org.muzaiten.ytm", s.key, "account", "org.muzaiten.ytm/media/recording/recording")});
                        batch.records.push_back({md::RecordKind::Listing, encodeListing(s.lstPubYt, "youtube", s.key, "public")});
                        batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, s.lstPubYt, "listing-of", s.recPub, "accepted")});
                    }
                    if (!IsolatedPair::submitSync(owner, this,
                            domain::CoreCommand{"seed-chunk-" + std::to_string(start), std::move(batch), {}}))
                        return false;
                }
                return true;
            }));

            // Bulk insert legacy media coordinates in one SQLite transaction.
            {
                QString sql = u"BEGIN;"_s;
                for (const auto &s : seeds) {
                    sql += QStringLiteral("INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');")
                               .arg(QString::fromStdString(s.key), QString::fromStdString(s.recOld));
                    sql += QStringLiteral("INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%2');")
                               .arg(QString::fromStdString(s.key), QString::fromStdString(s.lstOld));
                }
                sql += u"COMMIT;"_s;
                runSql(QString::fromStdString(pair.corePath->filePath()), sql);
            }

            const std::vector<domain::ExtensionConversionManifest> manifests{ytmConversionManifest()};
            std::string planDigest;
            {
                const auto ro = domain::CoreStore::open(*pair.corePath);
                QVERIFY(ro);
                const auto plan = ro->planExtensionObservationConversion(manifests, false);
                QVERIFY(plan);
                QCOMPARE(plan->counts.listingsMintedPublic, std::uint64_t(kVideos));
                QCOMPARE(plan->counts.recordingsMergedSameAs, std::uint64_t(kVideos));
                QCOMPARE(plan->counts.listingsLinkedSameAs, std::uint64_t(kVideos));
                QCOMPARE(plan->counts.listingOfLinksEmitted, std::uint64_t(kVideos));
                QCOMPARE(plan->counts.identifiedByLinksEmitted, std::uint64_t(kVideos));
                // 1,750 * 5 = 8,750 MDM records > 8,192 maxRecords.
                QVERIFY(plan->counts.listingsMintedPublic + plan->counts.recordingsMergedSameAs
                        + plan->counts.listingsLinkedSameAs + plan->counts.listingOfLinksEmitted
                        + plan->counts.identifiedByLinksEmitted > domain::CatalogueBatch::maxRecords);
                planDigest = plan->planDigest;
            }

            QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
                domain::ConvertExtensionObservations cmd{planDigest, manifests, nowMs + 100};
                domain::CoreResult<domain::CoreCommandOutcome> out = std::unexpected(domain::CoreError{});
                // 8,750 records span 3 dependency-closed acceptCatalogue chunks (<= 4,096 each) inside 1 atomic transaction.
                return IsolatedPair::submitSync(owner, this,
                           domain::CoreCommand{std::string(domain::identityConversionSentinelPrefix) + planDigest, std::move(cmd), {}},
                           &out)
                    && out && out->changed && !out->replayed && out->conversion.has_value()
                    && out->conversion->frontierAfter == out->conversion->frontierBefore + 3;
            }));

            // Verify idempotent re-run reports 0 planned actions.
            const auto roAfter = domain::CoreStore::open(*pair.corePath);
            QVERIFY(roAfter);
            const auto afterPlan = roAfter->planExtensionObservationConversion(manifests, false);
            QVERIFY(afterPlan);
            QCOMPARE(afterPlan->plannedActions, std::uint64_t(0));
            QCOMPARE(afterPlan->alreadyConverted, true);
        }
    }

    // Exports 6 portable documents (private, public-only sharing, and personal-included sharing
    // .mlb/.mzt) and validates every bundle with native DocumentReader plus external Python
    // mdcheck check/lint/dump subprocesses (which may take >1 s due to subprocess startup).
    void portableExportPassesMdcheckTwoTier()
    {
        const QString refRoot = qEnvironmentVariable("MUZAITEN_MUSICDATA_REFERENCE").trimmed();
        const bool requireMdcheck = qEnvironmentVariableIntValue("MUZAITEN_REQUIRE_MDCHECK") != 0;
        const bool runExternalMdcheck = !refRoot.isEmpty();
        QString mdcheckBin;
        QString profileDir;
        if (runExternalMdcheck) {
            mdcheckBin = QDir(refRoot).filePath(u"bin/mdcheck"_s);
            profileDir = QDir(refRoot).filePath(u"profiles/org.muzaiten"_s);
            QVERIFY2(QFileInfo::exists(mdcheckBin), qPrintable(u"Missing mdcheck binary: "_s + mdcheckBin));
            QVERIFY2(QFileInfo::exists(profileDir), qPrintable(u"Missing profile dir: "_s + profileDir));
        } else {
            QVERIFY2(!requireMdcheck, "MUZAITEN_REQUIRE_MDCHECK=1 but MUZAITEN_MUSICDATA_REFERENCE is not set");
        }

        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));
        QVERIFY(writeManifest(extDir, u"example.fixture"_s, QJsonObject{}));

        const std::int64_t nowMs = 1796240700000LL;
        const std::string vid = "dQw4w9WgXcQ";
        const std::string recOld = md::TypeId::mint("recording").format();
        const std::string lstOld = md::TypeId::mint("listing").format();
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPubYt = md::TypeId::mint("listing").format();
        const std::string recFix = md::TypeId::mint("recording").format();
        const std::string lstFix = md::TypeId::mint("listing").format();
        std::string playlistId;

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recOld, recPub, recFix})
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOld, "org.muzaiten.ytm", vid, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPubYt, "youtube-music", vid, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstFix, "example.fixture", "fx-9", "account", "example.fixture/conn-1/recording/recording")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstOld, "listing-of", recOld, "accepted")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPubYt, "listing-of", recPub, "accepted")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstFix, "listing-of", recFix, "accepted")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodePrivateMetadata(md::TypeId::mint("evidence").format(), recOld, pair.writerOrigin, nowMs, lstOld, "Legacy Title", "Private Label")});
            batch.records.push_back({md::RecordKind::Evidence,
                encodeCatalogueMetadata(md::TypeId::mint("evidence").format(), recPub, pair.writerOrigin, nowMs, "youtube", "video", vid, lstPubYt, "title", "Public Title")});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-exp", std::move(batch), {}}))
                return false;

            domain::AdmitListingChromaprint fpCmd;
            fpCmd.listing = lstOld;
            fpCmd.recording = recOld;
            fpCmd.algorithm = 2;
            fpCmd.durationMs = 213000;
            fpCmd.fingerprint = sampleFingerprintBytes(0xabcdef01u);
            fpCmd.at = nowMs;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-exp-fp", std::move(fpCmd), {}}))
                return false;

            domain::AdmitArtworkObservation artCmd;
            artCmd.recording = recOld;
            artCmd.service = "org.muzaiten.ytm";
            artCmd.artworkKey = "art-exp-1";
            artCmd.sha256.fill(0x55);
            artCmd.width = 192;
            artCmd.height = 192;
            artCmd.format = "rgba";
            artCmd.pdq.fill(0x20);
            artCmd.pdq[32] = 85;
            artCmd.at = nowMs;
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-exp-art", std::move(artCmd), {}}))
                return false;

            domain::CreatePlaylist pl;
            pl.name = "Export Playlist";
            auto makeOcc = [](std::string_view rec, std::string_view bound) {
                auto o = md::object();
                md::setMember(o, "status", md::stringValue("resolved"));
                md::setMember(o, "recording", md::stringValue(rec));
                if (!bound.empty()) md::setMember(o, "bound_to", md::stringValue(bound));
                auto disp = md::object();
                md::setMember(disp, "title", md::stringValue("Song"));
                md::setMember(o, "display", std::move(disp));
                return md::encodeRecord(o);
            };
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recOld, lstOld)});
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recPub, {})});
            domain::CoreResult<domain::CoreCommandOutcome> plOut = std::unexpected(domain::CoreError{});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-exp-pl", domain::PlaylistCommand{pl}, {}}, &plOut)
                || !plOut || !plOut->playlistId)
                return false;
            playlistId = *plOut->playlistId;
            return true;
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.fixture','conn-1','example.fixture','recording','fx-9','recording','%4');"
            "INSERT INTO ops_observation_identity VALUES(1,'example.fixture','conn-1','example.fixture','recording','fx-9','listing','%5');")
            .arg(QString::fromStdString(vid), QString::fromStdString(recOld), QString::fromStdString(lstOld))
            .arg(QString::fromStdString(recFix), QString::fromStdString(lstFix)));

        const auto preExistingIds = allCoreRecordIds(dbFile);

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.stderrBytes.constData());

        const auto postIds = allCoreRecordIds(dbFile);
        std::set<std::string> newlyMintedIds;
        for (const auto &id : postIds) {
            if (!preExistingIds.contains(id)) newlyMintedIds.insert(id);
        }
        QVERIFY(!newlyMintedIds.empty());

        // Export private, public-only sharing, and personal-included sharing .mlb and .mzt bundles.
        const auto privMlb = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"private.mlb"_s)).constData());
        const auto shareMlb = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"sharing.mlb"_s)).constData());
        const auto sharePersMlb = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"sharing-personal.mlb"_s)).constData());
        const auto privMzt = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"private.mzt"_s)).constData());
        const auto shareMzt = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"sharing.mzt"_s)).constData());
        const auto sharePersMzt = std::filesystem::path(QFile::encodeName(pair.root.filePath(u"sharing-personal.mzt"_s)).constData());

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            return IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mlb, privMlb, {}, {}, false})
                && IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mlb, shareMlb, {}, {}, true, {}, false})
                && IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mlb, sharePersMlb, {}, {}, true, {}, true})
                && IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mzt, privMzt, playlistId, {}, false})
                && IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mzt, shareMzt, playlistId, {}, true, {}, false})
                && IsolatedPair::exportSync(owner, this, domain::ExportPortable{md::Carrier::Mzt, sharePersMzt, playlistId, {}, true, {}, true});
        }));

        // Native DocumentReader validation on all 6 exports.
        for (const auto &path : {privMlb, shareMlb, sharePersMlb, privMzt, shareMzt, sharePersMzt}) {
            md::ReaderOptions opts;
            opts.structure.profile = md::ValueProfile::Muzaiten;
            const auto read = md::readDocumentFile(path, opts);
            QVERIFY(read.diagnostics.empty());
        }

        // Verify copied chromaprint/1 exists on the public listing in Core.
        QCOMPARE(queryInt(dbFile,
            QStringLiteral("SELECT count(*) FROM evidence e JOIN identity i ON i.rid=e.subject_rid "
                           "WHERE e.kind='chromaprint/1' AND i.public_id='%1'")
                .arg(QString::fromStdString(lstPubYt)).toUtf8().constData()),
            qint64(1));

        // Reference mdcheck check + lint (two-tier private/sharing validation when MUZAITEN_MUSICDATA_REFERENCE is set).
        if (!runExternalMdcheck) return;
        const auto runMdcheck = [&](const QStringList &args) -> std::pair<int, QByteArray> {
            QProcess p;
            p.start(mdcheckBin, args);
            if (!p.waitForFinished(30000)) {
                p.kill();
                p.waitForFinished(2000);
                return {-1, {}};
            }
            const QByteArray err = p.readAllStandardError();
            if (p.exitStatus() != QProcess::NormalExit) return {-1, err};
            if (p.exitCode() != 0) qWarning("mdcheck stderr: %s", err.constData());
            return {p.exitCode(), p.readAllStandardOutput()};
        };

        for (const auto &path : {privMlb, shareMlb, sharePersMlb, privMzt, shareMzt, sharePersMzt}) {
            const QString qpath = QFile::decodeName(path.c_str());
            const auto [chkCode, chkOut] = runMdcheck({u"check"_s, qpath, u"--profile"_s, profileDir});
            QVERIFY2(chkCode == 0, qPrintable(u"mdcheck check failed on "_s + qpath + u": "_s + QString::fromUtf8(chkOut)));

            const auto [lintCode, lintOut] = runMdcheck({u"lint"_s, qpath});
            QVERIFY2(lintCode == 0, qPrintable(u"mdcheck lint failed on "_s + qpath));
            const auto lintDoc = QJsonDocument::fromJson(lintOut);
            QVERIFY2(lintDoc.isArray(), "Expected a JSON array of lint findings");
            const auto lintArr = lintDoc.array();

            if (path == shareMlb || path == sharePersMlb || path == shareMzt || path == sharePersMzt) {
                QVERIFY2(lintArr.isEmpty(),
                    qPrintable(u"Sharing export must have 0 lint warnings on "_s + qpath + u", got: "_s + QString::fromUtf8(lintOut)));
            } else {
                // Private export: 0 warnings on any newly minted record; any advisory belongs strictly to retained legacy records.
                for (const auto &entry : lintArr) {
                    const std::string id = entry.toObject().value(u"id"_s).toString().toStdString();
                    QVERIFY2(!newlyMintedIds.contains(id),
                        qPrintable(u"Newly minted record produced lint warning: "_s + QString::fromUtf8(QJsonDocument(entry.toObject()).toJson(QJsonDocument::Compact))));
                    QVERIFY2(preExistingIds.contains(id),
                        qPrintable(u"Unexpected lint warning on unknown ID: "_s + QString::fromStdString(id)));
                }
            }
        }

        // Verify copied chromaprint/1 survives on lst_PUB (and private lst_OLD is stripped) in sharing exports
        // when evidence origin (personal) is included.
        for (const auto &path : {sharePersMlb, sharePersMzt}) {
            const QString qpath = QFile::decodeName(path.c_str());
            const auto [dumpCode, dumpOut] = runMdcheck({u"dump"_s, qpath});
            QCOMPARE(dumpCode, 0);
            QVERIFY2(dumpOut.contains("chromaprint/1"),
                qPrintable(u"Expected copied chromaprint/1 to survive in sharing export "_s + qpath
                    + u"\ndump=" + QString::fromUtf8(dumpOut)));
            QVERIFY2(!dumpOut.contains(QByteArray::fromStdString(lstOld)),
                qPrintable(u"Private lst_OLD leaked into sharing export "_s + qpath));
        }
    }

    void convertedAliasesPreserveBoundAccountOwnership()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::int64_t nowMs = 1796240800000LL;
        const std::string vid = "RbColl00001";
        const std::string recOld = md::TypeId::mint("recording").format();
        const std::string lstOld = md::TypeId::mint("listing").format();
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPub = md::TypeId::mint("listing").format();
        std::string playlistId;

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recOld)});
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recPub)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstOld, "ytm", vid, "account", "org.muzaiten.ytm/conn-1/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPub, "youtube-music", vid, "public")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstOld, "listing-of", recOld, "accepted")});
            batch.records.push_back({md::RecordKind::Link, encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPub, "listing-of", recPub, "accepted")});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-rb", std::move(batch), {}}))
                return false;

            domain::CreatePlaylist pl;
            pl.name = "RB Playlist";
            auto makeOcc = [](std::string_view rec, std::string_view bound) {
                auto o = md::object();
                md::setMember(o, "status", md::stringValue("resolved"));
                md::setMember(o, "recording", md::stringValue(rec));
                if (!bound.empty()) md::setMember(o, "bound_to", md::stringValue(bound));
                auto disp = md::object();
                md::setMember(disp, "title", md::stringValue("Track"));
                md::setMember(o, "display", std::move(disp));
                return md::encodeRecord(o);
            };
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recOld, {})});      // Unbound occurrence routes via lstPub.
            pl.occurrences.push_back(domain::PlaylistOccurrenceInput{makeOcc(recOld, lstOld)});
            domain::CoreResult<domain::CoreCommandOutcome> plOut = std::unexpected(domain::CoreError{});
            if (!IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-rb-pl", domain::PlaylistCommand{pl}, {}}, &plOut)
                || !plOut || !plOut->playlistId)
                return false;
            playlistId = *plOut->playlistId;
            return true;
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','recording','%1','listing','%3');")
            .arg(QString::fromStdString(vid), QString::fromStdString(recOld), QString::fromStdString(lstOld)));

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(), u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.stderrBytes.constData());

        // Core alias table already collapses lstOld -> lstPub via private-derived same-as.
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto canonLst = store->canonical(domain::AliasRelation::SameAs, lstOld);
            QVERIFY(canonLst);
            QCOMPARE(canonLst->canonical, lstPub);
            const auto retainedOwner = store->listingObservationOwner(lstOld);
            QVERIFY(retainedOwner && *retainedOwner);
            QCOMPARE((*retainedOwner)->account, std::string("conn-1"));
        }

        // Verify unbound occurrence routes through lstPub via LibraryReader without any account connection.
        ExtensionRouteEntry routeEntry;
        routeEntry.id = u"org.muzaiten.ytm"_s;
        routeEntry.name = u"YTM"_s;
        routeEntry.valid = true;
        routeEntry.enabled = true;
        routeEntry.declaresMediaResolve = true;
        routeEntry.grantedMediaResolve = true;
        routeEntry.services = {u"youtube-music"_s, u"youtube"_s};
        routeEntry.serviceItems = {
            {u"recording"_s, u"youtube"_s, u"video"_s, true},
        };
        const auto routing = ServiceRoutingTable::build({routeEntry});

        const StoreFile libFile = StoreFixtureFile::at(pair.root.filePath(u"library.sqlite"_s));
        {
            Database initDb(u"s1-3c-rb-lib"_s);
            QVERIFY(initDb.open(QString::fromStdString(libFile.path())));
        }
        LibraryReader::Paths readerPaths{libFile, {}, {}, {}};
        LibraryReader reader(readerPaths, std::make_shared<const domain::CorePath>(*pair.corePath));
        const auto closeReader = qScopeGuard([&] {
            bool stopped = false;
            auto stopConn = reader.stopped.connectScoped([&] { stopped = true; });
            reader.stop();
            (void)QTest::qWaitFor([&] { return stopped; }, 5000);
        });
        reader.setServiceRouting(routing);

        muzaiten::native::AliveGuard reqCtx;
        std::optional<Async::Result<LibraryReader::PlaylistSnapshot>> snapRes;
        reader.corePlaylists(reqCtx.token(), 1, QString::fromStdString(playlistId), true,
            [&](Async::Result<LibraryReader::PlaylistSnapshot> res) { snapRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }, 5000));
        QVERIFY(snapRes->ok() && snapRes->value.has_value());
        const auto &items = snapRes->value->items.value(snapRes->value->playlists.first().id);
        QCOMPARE(items.size(), 2);

        // Unbound occurrence routes cleanly to lstPub without account sign-in.
        QCOMPARE(items[0].status, PlaylistItemStatus::Matched);
        QCOMPARE(items[0].trackPath, (MediaRef{u"org.muzaiten.ytm"_s, QString::fromStdString(vid)}.toUri()));
        QCOMPARE(snapRes->value->tracks.value(items[0].occurrenceId).extensionListingId, QString::fromStdString(lstPub));

        // A public alias cannot authorize an occurrence bound to a private listing.
        QCOMPARE(items[1].boundSourceId, QString::fromStdString(lstOld));
        QVERIFY(items[1].trackPath.isEmpty());
        QCOMPARE(items[1].routeIssue.kind, ListingRouteFailure::Kind::AccountNotSignedIn);
        QVERIFY(!snapRes->value->tracks.contains(items[1].occurrenceId));

        routeEntry.usesConnections = true;
        routeEntry.activeAccountId = u"conn-1"_s;
        routeEntry.activeConnectionId = u"conn-1"_s;
        reader.setServiceRouting(ServiceRoutingTable::build({routeEntry}));
        snapRes.reset();
        reader.corePlaylists(reqCtx.token(), 2, QString::fromStdString(playlistId), true,
            [&](Async::Result<LibraryReader::PlaylistSnapshot> res) { snapRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return snapRes.has_value(); }, 5000));
        QVERIFY(snapRes->ok() && snapRes->value.has_value());
        const auto connected = snapRes->value->items.value(snapRes->value->playlists.first().id);
        QCOMPARE(connected.size(), 2);
        const auto bound = snapRes->value->tracks.value(connected[1].occurrenceId);
        QCOMPARE(bound.extensionListingId, QString::fromStdString(lstOld));
        QCOMPARE(bound.extensionConnectionId, u"conn-1"_s);
        QCOMPARE(bound.path, (MediaRef{u"org.muzaiten.ytm"_s, QString::fromStdString(vid)}.toUri()));
    }

    void v33ToV34MigrationAndFutureSchemaRefusal()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::string keyV33 = "MigV33Vid01";
        const std::string recV33 = md::TypeId::mint("recording").format();
        const std::string lstV33 = md::TypeId::mint("listing").format();
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recV33)});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstV33, "org.muzaiten.ytm", keyV33, "account", "org.muzaiten.ytm/media/recording/recording")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-v33-mig", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        // Seed v33 rows and downgrade cleanly to exact v33 schema (without v34 retirement/conversion tables).
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1',1,'recording','%2');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1',1,'listing','%3');"
            "DROP TABLE ops_retired_listing_owner;"
            "DROP TABLE ops_observation_identity_conversion;"
            "DROP TABLE ops_observation_identity_v29_retired;"
            "PRAGMA user_version = 33;"
            "PRAGMA wal_checkpoint(TRUNCATE);")
            .arg(QString::fromStdString(keyV33), QString::fromStdString(recV33), QString::fromStdString(lstV33)));
        QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(33));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_v29_retired'"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_conversion'"), qint64(0));

        // Read-only open at v33 succeeds without mutating the file and resolves observations.
        const QByteArray hashV33 = sha256File(dbFile);
        {
            const auto ro = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(ro.has_value(), ro ? "" : ro.error().detail.c_str());
            QCOMPARE(*ro->storeSchemaVersion(), 33);
            const auto hit = ro->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"media"_s,
                {u"org.muzaiten.ytm"_s, u"recording"_s, QString::fromStdString(keyV33)},
                md::RecordKind::Recording));
            QVERIFY(hit && hit->has_value());
            QCOMPARE(**hit, recV33);
        }
        QCOMPARE(sha256File(dbFile), hashV33);

        // Conversion refuses pre-v34 (v33) in both --dry-run and --apply with MigrationRequired without mutation.
        const auto v33Dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QCOMPARE(v33Dry.exitCode, 2);
        QCOMPARE(v33Dry.json.value(u"code"_s).toString(), u"MigrationRequired"_s);
        QCOMPARE(sha256File(dbFile), hashV33);

        const auto v33Apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, QString(64, QLatin1Char('b')), u"--extensions-path"_s, extDir});
        QCOMPARE(v33Apply.exitCode, 2);
        QCOMPARE(v33Apply.json.value(u"code"_s).toString(), u"MigrationRequired"_s);
        QCOMPARE(sha256File(dbFile), hashV33);

        // Writer open upgrades v33 -> v34 in O(1), creating both v34 tables and preserving all rows.
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &) { return true; }));
        runSql(dbFile, u"PRAGMA wal_checkpoint(TRUNCATE);"_s);
        QCOMPARE(queryInt(dbFile, "PRAGMA user_version"), qint64(34));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_v29_retired'"), qint64(1));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_conversion'"), qint64(1));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29_retired"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_conversion"), qint64(0));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=1"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64(2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM pragma_foreign_key_check"), qint64(0));

        // Verify SQLite header bytes 60..63 also report 34.
        {
            QFile f(dbFile);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const QByteArray hdr = f.read(68);
            QCOMPARE(hdr.size(), 68);
            const quint32 headerVer = (static_cast<quint32>(static_cast<unsigned char>(hdr[60])) << 24)
                | (static_cast<quint32>(static_cast<unsigned char>(hdr[61])) << 16)
                | (static_cast<quint32>(static_cast<unsigned char>(hdr[62])) << 8)
                | static_cast<quint32>(static_cast<unsigned char>(hdr[63]));
            QCOMPARE(headerVer, quint32(34));
        }

        // Verify FOREIGN KEY on ops_observation_identity_v29_retired rejects unknown v29 coordinates.
        {
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(dbFile).constData(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            const auto closeDb = qScopeGuard([&] { sqlite3_close(db); });
            QCOMPARE(sqlite3_exec(db, "PRAGMA foreign_keys = ON;", nullptr, nullptr, nullptr), SQLITE_OK);
            const int fkRc = sqlite3_exec(db,
                "INSERT INTO ops_observation_identity_v29_retired VALUES('no.ext','no.acct','no.svc','item','missing',1,'recording');",
                nullptr, nullptr, nullptr);
            QVERIFY2(fkRc != SQLITE_OK, "Foreign key into ops_observation_identity_v29 must reject missing rows");
        }

        // Active v29 lookup and conversion planning read dedicated operational tables only
        // and never consult ops_command receipts (even if an invalid or forged sentinel row is present).
        runSql(dbFile, QStringLiteral(
            "DELETE FROM ops_observation_identity WHERE scope=1 AND opaque_key='%1';"
            "INSERT INTO ops_command VALUES('s1-identity-conversion/1:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa','catalogue',X'00',X'ff',0);")
            .arg(QString::fromStdString(keyV33)));
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY2(store.has_value(), store ? "" : store.error().detail.c_str());
            const auto beforeRetire = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"media"_s,
                {u"org.muzaiten.ytm"_s, u"recording"_s, QString::fromStdString(keyV33)},
                md::RecordKind::Recording));
            QVERIFY2(beforeRetire.has_value() && beforeRetire->has_value(),
                     beforeRetire ? "missing v29 row" : beforeRetire.error().detail.c_str());
            QCOMPARE(**beforeRetire, recV33);
        }
        // Planning succeeds without reading ops_command, reports no applied sentinels, and never sets already_converted.
        {
            const auto dryWithCorruptCmd = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
                {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
            QVERIFY2(dryWithCorruptCmd.exitCode == 0, dryWithCorruptCmd.diag().constData());
            QVERIFY(dryWithCorruptCmd.json.value(u"applied_sentinels"_s).toArray().isEmpty());
            QVERIFY(!dryWithCorruptCmd.json.value(u"already_converted"_s).toBool());
        }
        // Retiring via ops_observation_identity_v29_retired hides the v29 row without deleting ops_observation_identity_v29.
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity_v29_retired VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1',1,'recording');")
            .arg(QString::fromStdString(keyV33)));
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY(store.has_value());
            const auto afterRetire = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                u"org.muzaiten.ytm"_s, u"media"_s,
                {u"org.muzaiten.ytm"_s, u"recording"_s, QString::fromStdString(keyV33)},
                md::RecordKind::Recording));
            QVERIFY(afterRetire.has_value() && !afterRetire->has_value());
            const auto recViaListing = store->recordingForHeldListing(lstV33);
            QVERIFY(recViaListing.has_value() && !recViaListing->has_value());
        }
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64(2));

        // Future schema version (v35) is refused cleanly with UnknownSchema without mutating the file.
        {
            const auto stores = StoreGeneration::select();
            const auto futureGen = domain::GenerationId::mint();
            const auto futureCore = domain::CorePath::checked(stores.profile(), futureGen);
            QVERIFY(futureCore.has_value());
            QVERIFY(QDir().mkpath(QFileInfo(QString::fromStdString(futureCore->filePath())).dir().absolutePath()));
            QVERIFY(QFile::copy(dbFile, QString::fromStdString(futureCore->filePath())));
            runSql(QString::fromStdString(futureCore->filePath()), u"PRAGMA user_version = 35; PRAGMA wal_checkpoint(TRUNCATE);"_s);
            const QByteArray futureHash = sha256File(QString::fromStdString(futureCore->filePath()));
            const auto refused = domain::CoreStore::open(*futureCore);
            QVERIFY(!refused.has_value());
            QCOMPARE(refused.error().code, domain::CoreErrorCode::UnknownSchema);
            QCOMPARE(sha256File(QString::fromStdString(futureCore->filePath())), futureHash);
        }
    }

    // Exercises multi-chunk conversion receipt storage (> 4 MiB report payload), dry-run convergence,
    // and idempotent replay within the shared writer/reader decoded-value budget.
    // Runs in ~2.5 s because it seeds 7,000 collision groups (14,000 v29 rows) to exceed the 4 MiB chunk threshold.
    void largeConversionReceiptChunksAppliesAndReplaysIdempotently()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::string lstSynRel = md::TypeId::mint("listing").format();
        const std::string lstSynArt = md::TypeId::mint("listing").format();
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstSynRel, "ytm", "BigChunkBase", "account", "org.muzaiten.ytm/conn-1/item/release")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstSynArt, "ytm", "BigChunkBase", "account", "org.muzaiten.ytm/conn-1/item/artist")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-big-chunk", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        // Seed 7,000 non-playable v29 collision groups (14,000 v29 rows, ~5.5 MiB report JSON > 4 MiB chunk target).
        constexpr int kGroups = 7000;
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','item','BigChunkBase',2,'listing','%1');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','item','BigChunkBase',4,'listing','%2');"
            "WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<%3) "
            "INSERT INTO ops_observation_identity_v29 "
            "SELECT extension,account,service,item,opaque_key||'-'||i,subject_kind,record_kind,public_id "
            "FROM ops_observation_identity_v29,n WHERE opaque_key='BigChunkBase';")
            .arg(QString::fromStdString(lstSynRel), QString::fromStdString(lstSynArt))
            .arg(kGroups));

        const QStringList baseArgs{u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir};
        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), baseArgs);
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const QString digest = dry.json.value(u"plan_digest"_s).toString();
        QCOMPARE(dry.json.value(u"retired_v29_mappings"_s).toArray().size(), (kGroups + 1) * 2);

        const QStringList confirmArgs = baseArgs + QStringList{u"--apply"_s, u"--confirm-digest"_s, digest};
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), confirmArgs);
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());
        QCOMPARE(apply.json.value(u"changed"_s).toBool(), true);
        QCOMPARE(apply.json.value(u"replayed"_s).toBool(), false);
        QCOMPARE(apply.json.value(u"retired_v29_mappings"_s).toArray().size(), (kGroups + 1) * 2);

        // Verify numbered chunk rows were committed in the same transaction under the shared budget.
        const qint64 chunkRows = queryInt(dbFile,
            "SELECT count(*) FROM ops_command WHERE client_id LIKE 's1-identity-conversion-chunk/1:%'");
        QVERIFY2(chunkRows >= 2, qPrintable(QStringLiteral("Expected >=2 receipt chunks, got %1").arg(chunkRows)));
        const qint64 maxReceiptBytes = queryInt(dbFile, "SELECT max(length(result)) FROM ops_command");
        QVERIFY2(maxReceiptBytes > 0 && static_cast<std::size_t>(maxReceiptBytes) <= domain::conversionReceiptMaxDecodedBytes,
                 qPrintable(QStringLiteral("maxReceiptBytes=%1").arg(maxReceiptBytes)));

        // Repeat dry-run reports 0 planned actions, already_converted=true, and only the primary sentinel.
        const auto repeatDry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), baseArgs);
        QVERIFY2(repeatDry.exitCode == 0, repeatDry.diag().constData());
        QCOMPARE(repeatDry.json.value(u"planned_actions"_s).toInt(), 0);
        QCOMPARE(repeatDry.json.value(u"already_converted"_s).toBool(), true);
        QCOMPARE(repeatDry.json.value(u"applied_sentinels"_s).toArray().size(), 1);
        QCOMPARE(repeatDry.json.value(u"applied_sentinels"_s).toArray().at(0).toString(),
                 u"s1-identity-conversion/1:"_s + digest);

        // Idempotent replay reassembles all numbered chunks and preserves the full report.
        const auto replay = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), confirmArgs);
        QVERIFY2(replay.exitCode == 0, replay.diag().constData());
        QCOMPARE(replay.json.value(u"replayed"_s).toBool(), true);
        QCOMPARE(replay.json.value(u"changed"_s).toBool(), false);
        QCOMPARE(replay.json.value(u"retired_v29_mappings"_s).toArray().size(), (kGroups + 1) * 2);
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29"), qint64((kGroups + 1) * 2));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_v29_retired"), qint64((kGroups + 1) * 2));
    }

    void postConversionLookupsAndAdmissionReuseCanonicalPair()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"data/extensions"_s);
        const QString binDir = pair.root.filePath(u"bin"_s);
        QVERIFY(QDir().mkpath(extDir) && QDir().mkpath(binDir));

        const QString connExtId = u"org.muzaiten.ytm"_s;
        const QString connlessExtId = u"org.muzaiten.ytm.connless"_s;
        const QString helperPath = binDir + u"/minimal_conn_helper.py"_s;
        {
            QFile hf(helperPath);
            QVERIFY(hf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            hf.write(R"PY(#!/usr/bin/env python3
import json, sys
def emit(obj):
    obj["v"] = 1
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()
for raw in sys.stdin:
    raw = raw.strip()
    if not raw:
        continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": sys.argv[1], "version": "1.0.0"},
              "capabilities": msg["granted"]})
        if "connections" in msg["granted"]:
            emit({"type": "request", "id": 1, "method": "connections.open",
                  "params": {"account": "acct-1", "name": "Account 1"}, "deadline_ms": 4000})
    elif t == "event":
        emit({"type": "ack", "seq": msg["seq"]})
    elif t == "reply":
        if "result" in msg and "connection" in msg["result"]:
            emit({"type": "notify", "name": "status",
                  "data": {**msg["result"], "capability": "media.resolve", "state": "ready"}})
    elif t == "request" and msg.get("method") == "shutdown":
        emit({"type": "reply", "id": msg["id"], "result": {}})
        break
)PY");
            hf.close();
            QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }

        const auto writeHelperManifest = [&](const QString &id, bool connected) {
            QJsonObject m = ytmManifestServiceFields();
            m.insert(u"manifest_version"_s, 1);
            m.insert(u"id"_s, id);
            m.insert(u"name"_s, id);
            m.insert(u"version"_s, u"1.0.0"_s);
            m.insert(u"executable"_s, helperPath);
            m.insert(u"args"_s, QJsonArray{id});
            m.insert(u"protocol_versions"_s, QJsonArray{1});
            m.insert(u"capabilities"_s, connected
                ? QJsonArray{u"connections"_s, u"media.resolve"_s}
                : QJsonArray{u"media.resolve"_s});
            QFile f(QDir(extDir).filePath(id + u".extension.json"_s));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
        };
        writeHelperManifest(connExtId, true);
        writeHelperManifest(connlessExtId, false);

        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(pair.root.path()));
        const auto stores = StoreGeneration::select();
        SettingsStore settings(pair.root.filePath(u"settings.sqlite"_s));
        ExtensionHost host(ExtensionHost::defaultPaths(stores.profile()), settings);
        const auto closeHost = qScopeGuard([&] {
            bool closed = false;
            host.shutdown(std::chrono::milliseconds(1500), [&](bool) { closed = true; });
            (void)QTest::qWaitFor([&] { return closed; }, 5000);
        });
        QVERIFY(QTest::qWaitFor([&] {
            return muzaiten::jsonqt::boolField(
                host.handleIpc(u"extensions-status"_s, muzaiten::native::Json::object()), "storage_ready");
        }));
        QVERIFY2(host.setEnabled(connExtId, true), qPrintable(host.lastError()));
        QVERIFY2(host.setEnabled(connlessExtId, true), qPrintable(host.lastError()));
        QVERIFY(muzaiten::jsonqt::boolField(
            host.handleIpc(u"extensions-connect"_s, muzaiten::native::Json{{"id", muzaiten::jsonqt::jstr(connExtId)}}), "ok"));
        QString connA;
        QVERIFY(QTest::qWaitFor([&] { connA = host.activeConnectionId(connExtId); return !connA.isEmpty(); }));

        const std::int64_t nowMs = 1796240900000LL;
        // (1) Legacy media pair + public Mahaf proof -> promotes to scope=0 (recPinPub, lstPinPub).
        const std::string keyPin = "PinReadVid1";
        const std::string recPinOld = md::TypeId::mint("recording").format();
        const std::string lstPinOld = md::TypeId::mint("listing").format();
        const std::string recPinPub = md::TypeId::mint("recording").format();
        const std::string lstPinPub = md::TypeId::mint("listing").format();

        // (2) Account-scoped connA pair + public proof -> promotes to scope=0 (recAcctPub, lstAcctPub).
        const std::string keyAcct = "AcctReadV02";
        const std::string recAcctOld = md::TypeId::mint("recording").format();
        const std::string lstAcctOld = md::TypeId::mint("listing").format();
        const std::string recAcctPub = md::TypeId::mint("recording").format();
        const std::string lstAcctPub = md::TypeId::mint("listing").format();

        // (3) Connectionless @extension pair + public proof -> promotes to scope=0 (recExtPub, lstExtPub).
        const std::string keyExt = "ExtReadV003";
        const std::string recExtOld = md::TypeId::mint("recording").format();
        const std::string lstExtOld = md::TypeId::mint("listing").format();
        const std::string recExtPub = md::TypeId::mint("recording").format();
        const std::string lstExtPub = md::TypeId::mint("listing").format();

        // (4) Unproved account pair (no public proof -> stays scope=1).
        const std::string keyPriv = "PrivOnlyV04";
        const std::string recPriv = md::TypeId::mint("recording").format();
        const std::string lstPriv = md::TypeId::mint("listing").format();

        // (5) Unpromoted retirements: synthetic non-playable collision + fabricated artist.
        const std::string keySyn = "UnpromSyn05";
        const std::string lstSynRel = md::TypeId::mint("listing").format();
        const std::string lstSynArt = md::TypeId::mint("listing").format();
        const std::string keyFabArt = "name-1234567890abcdef1234";
        const std::string artFab = md::TypeId::mint("artist").format();
        const std::string lstFabArt = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recPinOld, recPinPub, recAcctOld, recAcctPub, recExtOld, recExtPub, recPriv}) {
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            }
            batch.records.push_back({md::RecordKind::Artist, encodeAnchor(artFab, "Fabricated Artist")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstPinOld, "org.muzaiten.ytm", keyPin, "account", "org.muzaiten.ytm/media/recording/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstPinPub, "youtube-music", keyPin, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstAcctOld, "youtube-music", keyAcct, "account",
                              ("org.muzaiten.ytm/" + connA.toStdString() + "/video/recording"))});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstAcctPub, "youtube-music", keyAcct, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstExtOld, "youtube-music", keyExt, "account",
                              "org.muzaiten.ytm.connless/@extension/video/recording")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstExtPub, "youtube-music", keyExt, "public")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstPriv, "youtube-music", keyPriv, "account",
                              ("org.muzaiten.ytm/" + connA.toStdString() + "/video/recording"))});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstSynRel, "ytm", keySyn, "account", "org.muzaiten.ytm/conn-1/item/release")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstSynArt, "ytm", keySyn, "account", "org.muzaiten.ytm/conn-1/item/artist")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstFabArt, "ytm", keyFabArt, "account", "org.muzaiten.ytm/conn-1/artist/artist")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPinPub, "listing-of", recPinPub, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstAcctPub, "listing-of", recAcctPub, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstExtPub, "listing-of", recExtPub, "accepted")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPriv, "listing-of", recPriv, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-r7", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1','listing','%3');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1',1,'recording','%2');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','media','org.muzaiten.ytm','recording','%1',1,'listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','%4','youtube','video','%5','recording','%6');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','%4','youtube-music','video','%5','listing','%7');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm.connless','@extension','youtube','video','%8','recording','%9');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm.connless','@extension','youtube-music','video','%8','listing','%10');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','%4','youtube','video','%11','recording','%12');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','%4','youtube-music','video','%11','listing','%13');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','item','%14',2,'listing','%15');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','item','%14',4,'listing','%16');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%17','artist','%18');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%17','listing','%19');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','artist','%17',4,'artist','%18');"
            "INSERT INTO ops_observation_identity_v29 VALUES('org.muzaiten.ytm','conn-1','ytm','artist','%17',4,'listing','%19');")
            .arg(QString::fromStdString(keyPin), QString::fromStdString(recPinOld), QString::fromStdString(lstPinOld))
            .arg(connA, QString::fromStdString(keyAcct), QString::fromStdString(recAcctOld), QString::fromStdString(lstAcctOld))
            .arg(QString::fromStdString(keyExt), QString::fromStdString(recExtOld), QString::fromStdString(lstExtOld))
            .arg(QString::fromStdString(keyPriv), QString::fromStdString(recPriv), QString::fromStdString(lstPriv))
            .arg(QString::fromStdString(keySyn), QString::fromStdString(lstSynRel), QString::fromStdString(lstSynArt))
            .arg(QString::fromStdString(keyFabArt), QString::fromStdString(artFab), QString::fromStdString(lstFabArt)));

        const auto routing = host.serviceRouting();
        const MediaRef pinRef{connExtId, QString::fromStdString(keyPin)};
        const MediaRef acctRef{connExtId, QString::fromStdString(keyAcct)};
        const MediaRef extRef{connlessExtId, QString::fromStdString(keyExt)};

        // Before apply: pinned, unpinned, and @extension lookups all resolve to the original IDs.
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY(store.has_value());
            const auto pinBefore = resolveExtensionObservation(*store, *routing, pinRef, connA);
            QCOMPARE(pinBefore.recordingId, recPinOld);
            QCOMPARE(pinBefore.listingId, lstPinOld);
            const auto unpinBefore = resolveExtensionObservation(*store, *routing, pinRef, {});
            QCOMPARE(unpinBefore.recordingId, recPinOld);
            QCOMPARE(unpinBefore.listingId, lstPinOld);
            const auto acctBefore = resolveExtensionObservation(*store, *routing, acctRef, connA);
            QCOMPARE(acctBefore.recordingId, recAcctOld);
            QCOMPARE(acctBefore.listingId, lstAcctOld);
            const auto extBefore = resolveExtensionObservation(*store, *routing, extRef, {});
            QCOMPARE(extBefore.recordingId, recExtOld);
            QCOMPARE(extBefore.listingId, lstExtOld);
        }

        // Apply conversion.
        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s,
             u"--apply"_s, u"--confirm-digest"_s, dry.json.value(u"plan_digest"_s).toString(),
             u"--extensions-path"_s, extDir});
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());

        const auto sameCanonical = [](const domain::CoreStore &store, std::string_view a, std::string_view b) -> bool {
            if (a.empty() || b.empty()) return false;
            const auto ca = store.canonical(domain::AliasRelation::SameAs, a);
            const auto cb = store.canonical(domain::AliasRelation::SameAs, b);
            return ca && cb && !ca->canonical.empty() && ca->canonical == cb->canonical;
        };

        // After apply: pinned, unpinned, @extension, and held promoted public listing lookups all resolve to
        // canonical same-as equivalents; unauthorized pins and unpromoted retirements resolve to nothing.
        {
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY(store.has_value());

            const auto pinAfter = resolveExtensionObservation(*store, *routing, pinRef, connA);
            QVERIFY(pinAfter.found());
            QVERIFY(sameCanonical(*store, pinAfter.recordingId, recPinOld));
            QVERIFY(sameCanonical(*store, pinAfter.listingId, lstPinOld));

            const auto unpinAfter = resolveExtensionObservation(*store, *routing, pinRef, {});
            QVERIFY(unpinAfter.found());
            QVERIFY(sameCanonical(*store, unpinAfter.recordingId, recPinOld));
            QVERIFY(sameCanonical(*store, unpinAfter.listingId, lstPinOld));

            const auto acctAfter = resolveExtensionObservation(*store, *routing, acctRef, connA);
            QVERIFY(acctAfter.found());
            QVERIFY(sameCanonical(*store, acctAfter.recordingId, recAcctOld));
            QVERIFY(sameCanonical(*store, acctAfter.listingId, lstAcctOld));

            const auto extAfter = resolveExtensionObservation(*store, *routing, extRef, {});
            QVERIFY(extAfter.found());
            QVERIFY(sameCanonical(*store, extAfter.recordingId, recExtOld));
            QVERIFY(sameCanonical(*store, extAfter.listingId, lstExtOld));

            // Explicit @extension owner probe (as used by AppCore track flag resolution) also resolves.
            Track extProbe;
            extProbe.path = extRef.toUri();
            extProbe.extensionListing = TrackListingIdentity{
                .service = u"youtube-music"_s, .key = QString::fromStdString(keyExt),
                .ownerExtension = connlessExtId,
                .ownerAccount = QString(ExtensionCatalogue::extensionOwnerAccountToken),
                .instance = {}, .accountScoped = true,
            };
            const auto extProbeAfter = resolveExtensionObservation(*store, *routing, extProbe);
            QVERIFY(extProbeAfter.found());
            QVERIFY(sameCanonical(*store, extProbeAfter.recordingId, recExtOld));
            QVERIFY(sameCanonical(*store, extProbeAfter.listingId, lstExtOld));

            // Unauthorized connection pin is still refused after apply.
            const auto badPin = resolveExtensionObservation(*store, *routing, pinRef, u"conn-unauthorized"_s);
            QVERIFY(!badPin.found());

            // Held promoted public listing on a pinned track succeeds when authorized and fails when unauthorized.
            Track pinnedHeldPub;
            pinnedHeldPub.path = pinRef.toUri();
            pinnedHeldPub.extensionConnectionId = connA;
            pinnedHeldPub.extensionListingId = QString::fromStdString(lstPinPub);
            const auto heldPubOk = resolveExtensionObservation(*store, *routing, pinnedHeldPub);
            QVERIFY(heldPubOk.found() && heldPubOk.fromHeldListing);
            QVERIFY(sameCanonical(*store, heldPubOk.recordingId, recPinOld));
            QVERIFY(sameCanonical(*store, heldPubOk.recordingId, recPinPub));
            QCOMPARE(heldPubOk.listingId, lstPinPub);

            Track unauthHeldPub = pinnedHeldPub;
            unauthHeldPub.extensionConnectionId = u"conn-unauthorized"_s;
            QVERIFY(!resolveExtensionObservation(*store, *routing, unauthHeldPub).found());
            unauthHeldPub.extensionListing = TrackListingIdentity{
                .service = u"youtube-music"_s, .key = QString::fromStdString(keyPin),
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            QVERIFY(!resolveExtensionObservation(*store, *routing, unauthHeldPub).found());
            QCOMPARE(routing->routeTrack(unauthHeldPub).status, ServiceRouteResult::Status::AccountNotSignedIn);
            const auto staleOwnerKey = extensionTrackOwnerKey(unauthHeldPub, routing.get());
            QVERIFY(!staleOwnerKey || !staleOwnerKey->isPublic());

            // Account-scoped held listing is still rejected when Track claims explicit public scope.
            Track spoofedPub;
            spoofedPub.path = MediaRef{connExtId, QString::fromStdString(keyPriv)}.toUri();
            spoofedPub.extensionListingId = QString::fromStdString(lstPriv);
            spoofedPub.extensionListing = TrackListingIdentity{
                .service = u"youtube-music"_s, .key = QString::fromStdString(keyPriv),
                .ownerExtension = {}, .ownerAccount = {}, .instance = {}, .accountScoped = false,
            };
            QVERIFY(!resolveExtensionObservation(*store, *routing, spoofedPub).found());

            // Unpromoted retirements (synthetic non-playable collision + fabricated artist) resolve to nothing
            // across coordinate lookup AND live listing resolution helpers, while preserving historical ownership.
            const auto synLookup = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                connExtId, u"conn-1"_s, {u"ytm"_s, u"item"_s, QString::fromStdString(keySyn)}, md::RecordKind::Listing));
            QVERIFY(synLookup.has_value() && !synLookup->has_value());
            const auto fabLookup = store->observationIdentity(ExtensionCatalogue::ObservationIdentity::accountCoordinate(
                connExtId, u"conn-1"_s, {u"ytm"_s, u"artist"_s, QString::fromStdString(keyFabArt)}, md::RecordKind::Artist));
            QVERIFY(fabLookup.has_value() && !fabLookup->has_value());
            const auto retiredSubjects = store->listingResolvedSubjects(connExtId.toStdString(), "conn-1", lstFabArt);
            QVERIFY(retiredSubjects.has_value());
            QVERIFY2(retiredSubjects->empty(), retiredSubjects->empty() ? "" : retiredSubjects->front().c_str());
            const auto retiredListingForArtist = store->listingForResolvedSubject(connExtId.toStdString(), "conn-1", artFab, {});
            QVERIFY(retiredListingForArtist.has_value() && !retiredListingForArtist->has_value());
            const auto retiredRecForListing = store->recordingForHeldListing(lstPinOld);
            QVERIFY(retiredRecForListing.has_value() && !retiredRecForListing->has_value());
            const auto preservedHistOwner = store->listingObservationOwner(lstFabArt);
            QVERIFY(preservedHistOwner.has_value() && preservedHistOwner->has_value());
            QCOMPARE((*preservedHistOwner)->account, std::string("conn-1"));
        }

        // Admission after apply: pinned connected playback and connectionless @extension playback both reuse the
        // canonical promoted pair and mint zero recordings, zero listings, and zero ops_observation_identity rows.
        const qint64 recCountBefore = queryInt(dbFile, "SELECT count(*) FROM entity WHERE kind='recording'");
        const qint64 lstCountBefore = queryInt(dbFile, "SELECT count(*) FROM entity WHERE kind='listing'");
        const qint64 obsCountBefore = queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity");

        auto admitAndCheck = [&](const QString &cmdId, const Track &track,
                                 const std::string &origRec, const std::string &origLst) {
            auto prepared = host.prepareExtensionTrackObservation(track);
            QVERIFY2(prepared.has_value(), prepared ? "" : qPrintable(prepared.error()));
            domain::CoreResult<domain::CoreCommandOutcome> outcome;
            QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
                return IsolatedPair::submitSync(owner, this,
                    domain::CoreCommand{cmdId.toStdString(), std::move(*prepared), {}}, &outcome);
            }));
            QVERIFY2(outcome.has_value() && outcome->observation.has_value(),
                     outcome ? "missing observation" : outcome.error().detail.c_str());
            const auto store = domain::CoreStore::open(*pair.corePath);
            QVERIFY(store.has_value());
            QVERIFY(sameCanonical(*store, outcome->observation->subject, origRec));
            QVERIFY(sameCanonical(*store, outcome->observation->listing, origLst));
        };

        Track pinnedPlay;
        pinnedPlay.path = pinRef.toUri();
        pinnedPlay.title = u"Pinned After Conversion"_s;
        pinnedPlay.extensionConnectionId = connA;
        admitAndCheck(u"admit-post-conv-pin"_s, pinnedPlay, recPinOld, lstPinOld);

        Track acctPlay;
        acctPlay.path = acctRef.toUri();
        acctPlay.title = u"Account After Conversion"_s;
        acctPlay.extensionConnectionId = connA;
        admitAndCheck(u"admit-post-conv-acct"_s, acctPlay, recAcctOld, lstAcctOld);

        Track extPlay;
        extPlay.path = extRef.toUri();
        extPlay.title = u"Connless After Conversion"_s;
        admitAndCheck(u"admit-post-conv-ext"_s, extPlay, recExtOld, lstExtOld);

        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM entity WHERE kind='recording'"), recCountBefore);
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM entity WHERE kind='listing'"), lstCountBefore);
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity"), obsCountBefore);

        // The item key alone cannot select a listing on a different service.
        runSql(dbFile, QStringLiteral(
            "UPDATE ops_observation_identity SET service='youtube' "
            "WHERE scope=0 AND service='youtube-music' AND opaque_key='%1' AND record_kind='listing'")
            .arg(QString::fromStdString(keyAcct)));
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity WHERE scope=0 "
            "AND service='youtube' AND opaque_key='AcctReadV02' AND record_kind='listing'"), 1);
        auto crossService = host.prepareExtensionTrackObservation(acctPlay);
        QVERIFY(crossService.has_value());
        domain::CoreResult<domain::CoreCommandOutcome> crossResult;
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            return IsolatedPair::submitSync(owner, this,
                domain::CoreCommand{"admit-other-service", std::move(*crossService), {}}, &crossResult);
        }));
        QVERIFY(crossResult && crossResult->observation);
        QVERIFY(crossResult->observation->listing.empty());
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM entity WHERE kind='listing'"), lstCountBefore);
    }

    void multipleConflictsInOneComponentReportEveryEndpoint()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::int64_t nowMs = 1796241000000LL;
        const std::string keyVid = "MultiNegV01";
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPub = md::TypeId::mint("listing").format();
        const std::string recA = md::TypeId::mint("recording").format();
        const std::string lstA = md::TypeId::mint("listing").format();
        const std::string recB = md::TypeId::mint("recording").format();
        const std::string lstB = md::TypeId::mint("listing").format();
        const std::string recC = md::TypeId::mint("recording").format();
        const std::string lstC = md::TypeId::mint("listing").format();
        const std::string recD = md::TypeId::mint("recording").format();
        const std::string lstD = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            for (const auto &r : {recPub, recA, recB, recC, recD}) {
                batch.records.push_back({md::RecordKind::Recording, encodeAnchor(r)});
            }
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPub, "youtube-music", keyVid, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstA, "youtube-music", keyVid, "account", "org.muzaiten.ytm/conn-a/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstB, "youtube-music", keyVid, "account", "org.muzaiten.ytm/conn-b/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstC, "youtube-music", keyVid, "account", "org.muzaiten.ytm/conn-c/video/recording")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstD, "youtube-music", keyVid, "account", "org.muzaiten.ytm/conn-d/video/recording")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPub, "listing-of", recPub, "accepted")});
            // Two independent standing negative same-as edges inside the same single-group component.
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs,
                           std::min(recA, recB), "same-as", std::max(recA, recB), "rejected")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs,
                           std::min(recC, recD), "same-as", std::max(recC, recD), "retracted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-multi-neg", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube','video','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube-music','video','%1','listing','%3');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-b','youtube','video','%1','recording','%4');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-b','youtube-music','video','%1','listing','%5');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-c','youtube','video','%1','recording','%6');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-c','youtube-music','video','%1','listing','%7');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-d','youtube','video','%1','recording','%8');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-d','youtube-music','video','%1','listing','%9');")
            .arg(QString::fromStdString(keyVid), QString::fromStdString(recA), QString::fromStdString(lstA))
            .arg(QString::fromStdString(recB), QString::fromStdString(lstB), QString::fromStdString(recC), QString::fromStdString(lstC))
            .arg(QString::fromStdString(recD), QString::fromStdString(lstD)));

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        QCOMPARE(dry.json.value(u"planned_actions"_s).toInt(), 0);
        const QJsonArray anomalies = dry.json.value(u"anomalies"_s).toArray();
        QCOMPARE(anomalies.size(), 1);
        const QJsonObject anomaly = anomalies.at(0).toObject();
        QCOMPARE(anomaly.value(u"code"_s).toString(), u"standing_negative_same_as"_s);
        QSet<QString> reportedIds;
        for (const QJsonValue &v : anomaly.value(u"ids"_s).toArray()) {
            reportedIds.insert(v.toString());
        }
        QVERIFY2(reportedIds.contains(QString::fromStdString(recA)), "Missing first conflict endpoint recA");
        QVERIFY2(reportedIds.contains(QString::fromStdString(recB)), "Missing first conflict endpoint recB");
        QVERIFY2(reportedIds.contains(QString::fromStdString(recC)), "Missing second conflict endpoint recC");
        QVERIFY2(reportedIds.contains(QString::fromStdString(recD)), "Missing second conflict endpoint recD");
        QCOMPARE(reportedIds.size(), 4);
    }

    void malformedConversionReceiptsFailClosedOnReplayWithoutBreakingDryRun()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::string keyFab = "name-abcdef0123456789abcd";
        const std::string artFab = md::TypeId::mint("artist").format();
        const std::string lstFab = md::TypeId::mint("listing").format();
        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Artist, encodeAnchor(artFab, "Receipt Test Artist")});
            batch.records.push_back({md::RecordKind::Listing,
                encodeListing(lstFab, "ytm", keyFab, "account", "org.muzaiten.ytm/conn-1/artist/artist")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-malformed-rcpt", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%1','artist','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-1','ytm','artist','%1','listing','%3');")
            .arg(QString::fromStdString(keyFab), QString::fromStdString(artFab), QString::fromStdString(lstFab)));

        const QStringList baseArgs{u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir};
        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), baseArgs);
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        const QString digest = dry.json.value(u"plan_digest"_s).toString();
        const QStringList applyArgs = baseArgs + QStringList{u"--apply"_s, u"--confirm-digest"_s, digest};

        const auto apply = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
        QVERIFY2(apply.exitCode == 0, apply.diag().constData());
        QCOMPARE(queryInt(dbFile, "SELECT count(*) FROM ops_observation_identity_conversion"), qint64(1));

        const QString sentinelId = u"s1-identity-conversion/1:"_s + digest;
        const auto replaceReceiptBytes = [&](const md::Bytes &raw) {
            const QByteArray hex = QByteArray(reinterpret_cast<const char *>(raw.data()),
                                              static_cast<qsizetype>(raw.size())).toHex();
            runSql(dbFile, QStringLiteral("UPDATE ops_command SET result=X'%1' WHERE client_id='%2';")
                .arg(QString::fromLatin1(hex), sentinelId));
        };

        // 1. Corrupt CBOR bytes on sentinel row -> replay fails closed (Storage), dry-run remains healthy.
        replaceReceiptBytes(md::Bytes{0xff});
        const auto replayCorrupt = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
        QCOMPARE(replayCorrupt.exitCode, 1);
        QCOMPARE(replayCorrupt.json.value(u"code"_s).toString(), u"Storage"_s);

        const auto dryAfterCorrupt = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), baseArgs);
        QVERIFY2(dryAfterCorrupt.exitCode == 0, dryAfterCorrupt.diag().constData());
        QCOMPARE(dryAfterCorrupt.json.value(u"already_converted"_s).toBool(), true);

        // A well-formed JSON object alone cannot attest a completed conversion.
        {
            auto m = md::object();
            md::setMember(m, "changed", md::Value{true});
            md::setMember(m, "revisions", md::Value{md::Value::Array{}});
            auto conv = md::object();
            md::setMember(conv, "plan-digest", md::stringValue(digest.toStdString()));
            md::setMember(conv, "frontier-before", md::Value{std::uint64_t{0}});
            md::setMember(conv, "frontier-after", md::Value{std::uint64_t{1}});
            md::setMember(conv, "planned-actions", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-json", md::stringValue("{}"));
            md::setMember(m, "conversion", std::move(conv));
            replaceReceiptBytes(md::encodeRecord(m));
            const auto rep = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(rep.exitCode, 1);
            QCOMPARE(rep.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(rep.json.value(u"error"_s).toString().contains(u"Mismatched"_s));
        }

        // 2. Oversized chunk count (> conversionReceiptMaxChunkCount) -> rejected before allocation.
        {
            auto m = md::object();
            md::setMember(m, "changed", md::Value{true});
            md::setMember(m, "revisions", md::Value{md::Value::Array{}});
            auto conv = md::object();
            md::setMember(conv, "plan-digest", md::stringValue(digest.toStdString()));
            md::setMember(conv, "frontier-before", md::Value{std::uint64_t{0}});
            md::setMember(conv, "frontier-after", md::Value{std::uint64_t{1}});
            md::setMember(conv, "planned-actions", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-chunks", md::Value{static_cast<std::uint64_t>(domain::conversionReceiptMaxChunkCount + 1)});
            md::setMember(conv, "report-bytes", md::Value{std::uint64_t{1024}});
            md::setMember(conv, "report-sha256", md::stringValue(std::string(64, '0')));
            md::setMember(m, "conversion", std::move(conv));
            replaceReceiptBytes(md::encodeRecord(m));
            const auto rep = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(rep.exitCode, 1);
            QCOMPARE(rep.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(rep.json.value(u"error"_s).toString().contains(u"chunked"_s));
        }

        // 3. Ambiguous receipt carrying BOTH inline report-json and report-chunks -> rejected.
        {
            auto m = md::object();
            md::setMember(m, "changed", md::Value{true});
            md::setMember(m, "revisions", md::Value{md::Value::Array{}});
            auto conv = md::object();
            md::setMember(conv, "plan-digest", md::stringValue(digest.toStdString()));
            md::setMember(conv, "frontier-before", md::Value{std::uint64_t{0}});
            md::setMember(conv, "frontier-after", md::Value{std::uint64_t{1}});
            md::setMember(conv, "planned-actions", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-json", md::stringValue("{}"));
            md::setMember(conv, "report-chunks", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-bytes", md::Value{std::uint64_t{2}});
            md::setMember(conv, "report-sha256", md::stringValue(std::string(64, '0')));
            md::setMember(m, "conversion", std::move(conv));
            replaceReceiptBytes(md::encodeRecord(m));
            const auto rep = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(rep.exitCode, 1);
            QCOMPARE(rep.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(rep.json.value(u"error"_s).toString().contains(u"Ambiguous"_s));
        }

        // 4. Missing chunk row, corrupt chunk CBOR, and valid-CBOR chunk with tampered checksum -> all rejected.
        {
            auto m = md::object();
            md::setMember(m, "changed", md::Value{true});
            md::setMember(m, "revisions", md::Value{md::Value::Array{}});
            auto conv = md::object();
            md::setMember(conv, "plan-digest", md::stringValue(digest.toStdString()));
            md::setMember(conv, "frontier-before", md::Value{std::uint64_t{0}});
            md::setMember(conv, "frontier-after", md::Value{std::uint64_t{1}});
            md::setMember(conv, "planned-actions", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-chunks", md::Value{std::uint64_t{1}});
            md::setMember(conv, "report-bytes", md::Value{std::uint64_t{2}});
            md::setMember(conv, "report-sha256", md::stringValue(std::string(64, 'f')));
            md::setMember(m, "conversion", std::move(conv));
            replaceReceiptBytes(md::encodeRecord(m));
            // Missing chunk row:
            const auto repMissing = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(repMissing.exitCode, 1);
            QCOMPARE(repMissing.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(repMissing.json.value(u"error"_s).toString().contains(u"Missing"_s));

            // Corrupt CBOR chunk row:
            const QString chunkId = u"s1-identity-conversion-chunk/1:"_s + digest + u":0"_s;
            runSql(dbFile, QStringLiteral(
                "INSERT INTO ops_command VALUES('%1','catalogue',X'00',X'ff',1);").arg(chunkId));
            const auto repCorruptChunk = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(repCorruptChunk.exitCode, 1);
            QCOMPARE(repCorruptChunk.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(repCorruptChunk.json.value(u"error"_s).toString().contains(u"Corrupt"_s));

            // Valid CBOR chunk row whose assembled JSON fails SHA-256 verification:
            auto chunkVal = md::object();
            md::setMember(chunkVal, "plan-digest", md::stringValue(digest.toStdString()));
            md::setMember(chunkVal, "index", md::Value{std::uint64_t{0}});
            md::setMember(chunkVal, "data", md::Value{md::Bytes{'{', '}'}});
            auto chunkWrap = md::object();
            md::setMember(chunkWrap, "conversion-chunk", std::move(chunkVal));
            const auto chunkRaw = md::encodeRecord(chunkWrap);
            const QByteArray chunkHex = QByteArray(reinterpret_cast<const char *>(chunkRaw.data()),
                                                   static_cast<qsizetype>(chunkRaw.size())).toHex();
            runSql(dbFile, QStringLiteral("UPDATE ops_command SET result=X'%1' WHERE client_id='%2';")
                .arg(QString::fromLatin1(chunkHex), chunkId));
            const auto repTampered = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(), applyArgs);
            QCOMPARE(repTampered.exitCode, 1);
            QCOMPARE(repTampered.json.value(u"code"_s).toString(), u"Storage"_s);
            QVERIFY(repTampered.json.value(u"error"_s).toString().contains(u"checksum"_s));
        }
    }

    void boundedConversionReportTruncatesDetailArraysDeterministically()
    {
        domain::ExtensionConversionReport report;
        report.planDigest = std::string(64, 'a');
        report.frontierBefore = 10;
        report.frontierAfter = 11;
        report.plannedActions = 200;
        report.appliedSentinels = {"s1-identity-conversion/1:" + report.planDigest};
        report.counts.collisionGroupsResolved = 100;
        report.counts.unprovedAccountRows = 100;
        for (int i = 0; i < 100; ++i) {
            report.unprovedRows.push_back(domain::UnprovedAccountRowEntry{
                md::TypeId::mint("recording").format(),
                "org.muzaiten.ytm", "conn-1", "youtube", "video",
                "UnprovedKey" + std::to_string(i), "recording", "no_public_proof"
            });
            report.retiredV29Mappings.push_back(domain::V29MappingEntry{
                "org.muzaiten.ytm", "conn-1", "ytm", "item",
                "RetiredKey" + std::to_string(i), 2, "listing",
                md::TypeId::mint("listing").format()
            });
        }

        // Tight budget forces truncation while preserving counts, digest, and applied_sentinels.
        constexpr std::size_t kBudget = 4096;
        const std::string bounded = domain::serializeBoundedConversionReportJson(report, kBudget);
        QVERIFY(!bounded.empty());
        QVERIFY(bounded.size() <= kBudget);

        const auto parsed = QJsonDocument::fromJson(QByteArray::fromStdString(bounded));
        QVERIFY(parsed.isObject());
        const auto obj = parsed.object();
        QCOMPARE(obj.value(u"report_truncated"_s).toBool(), true);
        QCOMPARE(obj.value(u"plan_digest"_s).toString(), QString::fromStdString(report.planDigest));
        QCOMPARE(obj.value(u"counts"_s).toObject().value(u"unproved_account_rows"_s).toInt(), 100);
        QCOMPARE(obj.value(u"counts"_s).toObject().value(u"collision_groups_resolved"_s).toInt(), 100);
        QCOMPARE(obj.value(u"applied_sentinels"_s).toArray().size(), 1);
        QVERIFY(obj.value(u"unproved_rows"_s).toArray().size() < 100);
        QVERIFY(obj.value(u"retired_v29_mappings"_s).toArray().size() < 100);

        // Impossibly tiny budget fails closed with ResourceRefused.
        bool refused = false;
        try {
            (void)domain::serializeBoundedConversionReportJson(report, 16);
        } catch (const domain::detail::Failure &err) {
            refused = err.error.code == domain::CoreErrorCode::ResourceRefused;
        }
        QVERIFY(refused);
    }

    void projectionValidityRejectsDistinctPublicListingInAccountCoord()
    {
        IsolatedPair pair;
        QVERIFY(pair.init(this));

        const QString extDir = pair.root.filePath(u"manifests"_s);
        QVERIFY(writeManifest(extDir, u"org.muzaiten.ytm"_s, ytmManifestServiceFields()));

        const std::int64_t nowMs = 1796241100000LL;
        const std::string keyVid = "ProjPubV001";
        const std::string recPub = md::TypeId::mint("recording").format();
        const std::string lstPubTarget = md::TypeId::mint("listing").format();
        const std::string recAcct = md::TypeId::mint("recording").format();
        const std::string lstPubDistinct = md::TypeId::mint("listing").format();

        QVERIFY(pair.withOwner([&](domain::DomainCoordinator &owner) {
            domain::AdmitCatalogue batch;
            batch.origin = pair.writerOrigin;
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recPub)});
            batch.records.push_back({md::RecordKind::Recording, encodeAnchor(recAcct)});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPubTarget, "youtube-music", keyVid, "public")});
            batch.records.push_back({md::RecordKind::Listing, encodeListing(lstPubDistinct, "youtube", keyVid, "public")});
            batch.records.push_back({md::RecordKind::Link,
                encodeLink(md::TypeId::mint("link").format(), pair.writerOrigin, nowMs, lstPubTarget, "listing-of", recPub, "accepted")});
            return IsolatedPair::submitSync(owner, this, domain::CoreCommand{"seed-proj-pub", std::move(batch), {}});
        }));

        const QString dbFile = QString::fromStdString(pair.corePath->filePath());
        // Account-scoped observation coordinate points to a distinct held scope="public" listing.
        runSql(dbFile, QStringLiteral(
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube','video','%1','recording','%2');"
            "INSERT INTO ops_observation_identity VALUES(1,'org.muzaiten.ytm','conn-a','youtube-music','video','%1','listing','%3');")
            .arg(QString::fromStdString(keyVid), QString::fromStdString(recAcct), QString::fromStdString(lstPubDistinct)));

        const auto dry = runMuzaitenCtl(pair.root.path(), pair.runtimeDir, pair.generation.text(),
            {u"--json"_s, u"identity"_s, u"convert-extension-observations"_s, u"--extensions-path"_s, extDir});
        QVERIFY2(dry.exitCode == 0, dry.diag().constData());
        QCOMPARE(dry.json.value(u"planned_actions"_s).toInt(), 0);
        const QJsonArray anomalies = dry.json.value(u"anomalies"_s).toArray();
        bool sawPublicListingAnomaly = false;
        for (const QJsonValue &v : anomalies) {
            const auto obj = v.toObject();
            if (obj.value(u"code"_s).toString() == u"conflicting_public_listing_in_account_coord"_s) {
                sawPublicListingAnomaly = true;
            }
        }
        QVERIFY2(sawPublicListingAnomaly,
            qPrintable(QString::fromUtf8(QJsonDocument(anomalies).toJson(QJsonDocument::Compact))));
    }
};

QTEST_GUILESS_MAIN(TestS1IdentityConversion)
#include "test_s1_identity_conversion.moc"
