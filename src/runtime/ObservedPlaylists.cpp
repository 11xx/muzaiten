#include "runtime/ObservedPlaylists.h"

#include "runtime/JsonQt.h"
#include "domain/CoreSql.h"
#include "extensions/ExtensionTypes.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "runtime/ObservedArtwork.h"
#include "runtime/ObservedExport.h"

#include <QSet>

#include <chrono>
#include <map>
#include <sstream>

namespace {
namespace sql = muzaiten::domain::detail;
namespace md = muzaiten::musicdata;
namespace jsonqt = muzaiten::jsonqt;
using Db = sql::Database;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
using namespace Qt::StringLiterals;

void require(bool valid, const char *message)
{
    if (!valid) sql::fail(muzaiten::domain::CoreErrorCode::Rejected, message);
}

QString mint(std::string_view kind)
{
    return QString::fromStdString(md::TypeId::mint(kind).format());
}

std::string json(const Object &record)
{
    return muzaiten::native::dumpJson(record);
}

Object parse(std::string_view bytes)
{
    auto parsed = muzaiten::native::parseJson(bytes);
    require(parsed.has_value() && parsed->is_object(), "Damaged playlist record");
    return std::move(*parsed);
}

// Revisions are append-only. A single transaction advances the saved head
// independently of the newest observed version, including across restarts.
void schema(const Db &db, bool writable)
{
    constexpr int application = 0x4d5a4f50; // MZOP
    if (writable && sql::pragma(db, "PRAGMA application_id") == 0) {
        require(sql::pragma(db, "SELECT count(*) FROM sqlite_schema") == 0, "Unexpected playlist database");
        db.exec("PRAGMA application_id=0x4d5a4f50; PRAGMA user_version=2;"
                "CREATE TABLE playlists(id TEXT PRIMARY KEY,service TEXT,account TEXT,key TEXT,"
                " extension TEXT,generation INTEGER,head TEXT,latest TEXT,UNIQUE(service,account,key));"
                "CREATE TABLE versions(seq INTEGER PRIMARY KEY,id TEXT NOT NULL REFERENCES playlists(id),"
                " revision TEXT UNIQUE NOT NULL,summary TEXT NOT NULL,items BLOB NOT NULL);"
                "CREATE INDEX history ON versions(id,seq);");
    }
    const auto version = sql::pragma(db, "PRAGMA user_version");
    require(sql::pragma(db, "PRAGMA application_id") == application
            && (version == 1 || version == 2), "Unsupported playlist database");
    if (writable && version == 1) db.exec("PRAGMA user_version=2");
}

template<class F>
auto accessStore(const std::string &data, bool write, QString *error, F call,
                 decltype(call(std::declval<const Db &>())) fallback = {})
    -> decltype(call(std::declval<const Db &>()))
{
    using Result = decltype(call(std::declval<const Db &>()));
    if (error) error->clear();
    const auto result = sql::storeResult([&]() -> Result {
        require(!data.empty() && data.front() == '/', "Missing playlist data directory");
        const auto root = StorePaths::resolvedPath(data);
        const auto path = root / "observed-playlists.sqlite";
        StorePaths::checkDatabase(path.string(), root, true);
        if (!sql::privateFileExists(path)) {
            if (!write) return fallback;
            sql::createPrivateDirectories(root);
            sql::seedDatabase(path);
        }
        Db db(path, write);
        if (write) db.exec("PRAGMA synchronous=FULL");
        sql::Transaction transaction(db, write);
        schema(db, write);
        auto value = call(db);
        transaction.commit();
        return value;
    });
    if (!result) {
        if (error) *error = QString::fromStdString(result.error().detail);
        return fallback;
    }
    return *result;
}

Object summary(const sql::Query &query)
{
    auto record = parse(query.text(0));
    record["latest_observation"] = std::string(query.text(1));
    return record;
}

// The compressed payload keeps history evidence private and out of list queries.
// Schema 1 arrays contain neither observation boundaries nor control identities.
Array unpack(md::ByteView raw, const Object &record, Object *history)
{
    const auto uncompressed = qUncompress(raw.data(), qsizetype(raw.size()));
    const auto parsed = jsonqt::parseJsonBytes(uncompressed);
    require(parsed.has_value(), "Damaged playlist contents");
    const Object *rows = nullptr;
    if (parsed->is_array()) {
        rows = &(*parsed);
    } else if (parsed->is_object()) {
        rows = jsonqt::findField(*parsed, "items");
    }
    require(rows && rows->is_array()
            && static_cast<qint64>(rows->size()) == jsonqt::int64Field(record, "count", -1),
            "Damaged playlist contents");
    if (history) *history = parsed->is_object() ? jsonqt::fieldObject(*parsed, "history") : Object::object();
    return *rows;
}

Object fetch(const Db &db, const QString &id, const QString &revision = {}, Object *history = nullptr)
{
    sql::Query q(db, "SELECT v.summary,p.latest,v.items FROM playlists p JOIN versions v ON v.id=p.id"
                     " AND v.revision=coalesce(nullif(?2,''),p.head) WHERE p.id=?1",
                 id.toStdString(), revision.toStdString());
    if (!q.next()) return Object::object();
    auto record = summary(q);
    record["items"] = unpack(q.bytes(2), record, history);
    return record;
}

QString findId(const Db &db, const QString &service, const QString &account, const QString &key)
{
    sql::Query q(db, "SELECT id FROM playlists WHERE service=? AND account=? AND key=?",
                 service.toStdString(), account.toStdString(), key.toStdString());
    return q.next() ? QString::fromUtf8(q.text(0)) : QString{};
}

using Order = QList<QString>;

Order identities(const Array &items)
{
    Order result;
    if (!items.is_array()) return result;
    for (const auto &v : items) result.append(jsonqt::qstr(v, "occurrence_id"));
    return result;
}

// An accepted upstream replacement applies exactly the differences against
// the saved order. Absence requires a complete reading. Compare relative order
// among survivors so insertions and removals alone never imply moves.
Array changes(const Order &base, const Order &next, bool complete)
{
    const QSet<QString> before(base.begin(), base.end()), after(next.begin(), next.end());
    Array result = Array::array();
    Order survivors;
    for (const auto &id : base) {
        if (after.contains(id)) survivors.append(id);
        else if (!complete) return Array::array();
        else result.push_back(Object{{"kind", "absence"}, {"id", jsonqt::jstr(id)}});
    }
    QSet<QString> placed;
    qsizetype rank = 0;
    QString previous;
    for (const auto &id : next) {
        while (rank < survivors.size() && placed.contains(survivors.at(rank))) ++rank;
        const bool added = !before.contains(id);
        const bool moved = !added && survivors.at(rank) != id;
        placed.insert(id);
        if (added || moved) {
            Object change = {{"kind", added ? "addition" : "move"}, {"id", jsonqt::jstr(id)}};
            if (!previous.isEmpty()) change["below"] = jsonqt::jstr(previous);
            result.push_back(std::move(change));
        }
        previous = id;
    }
    return result;
}

Object save(const Db &db, Object record, const Array &items, bool advance, bool upstream,
            const Object &current = Object::object(), Object history = Object::object())
{
    const auto before = identities(jsonqt::fieldArray(current, "items"));
    const auto after = identities(items);
    history["advanced"] = advance;
    history["after"] = jsonqt::jstr(jsonqt::qstr(current, "revision"));
    if (upstream) {
        history["version"] = jsonqt::jstr(mint("version"));
        Object openers = Object::object();
        const QSet<QString> saved(before.begin(), before.end());
        for (const auto &place : after)
            if (!saved.contains(place)) openers[jsonqt::jstr(place)] = jsonqt::jstr(mint("episode"));
        history["openers"] = std::move(openers);
    }
    if (current.empty()) {
        history["cause"] = upstream ? "first-source-version" : "snapshot";
    } else if (advance && upstream) {
        const auto delta = changes(before, after, jsonqt::boolField(record, "complete", false));
        if (!delta.empty() && jsonqt::fieldValue(current, "ordering") == jsonqt::fieldValue(record, "ordering")) {
            history["cause"] = "apply";
            history["proposal"] = jsonqt::jstr(mint("proposal"));
            history["changes"] = delta;
        } else if (before == after && jsonqt::fieldValue(current, "ordering") != jsonqt::fieldValue(record, "ordering")) {
            history["cause"] = "ordering";
            history["previous"] = jsonqt::fieldValue(current, "ordering");
        }
    } else if (advance && before != after) {
        const QSet<QString> retained(after.begin(), after.end());
        auto remaining = before;
        remaining.removeIf([&](const QString &entry) { return !retained.contains(entry); });
        if (remaining == after && before.size() == after.size() + 1) {
            history["cause"] = "remove";
            for (const auto &entry : before)
                if (!retained.contains(entry)) history["removed"] = jsonqt::jstr(entry);
        } else if (before.size() == after.size() && remaining.size() == before.size()) {
            history["cause"] = "reorder";
        }
    }
    const QString id = jsonqt::qstr(record, "id");
    const QString revision = mint("revision");
    record.erase("items");
    record["revision"] = jsonqt::jstr(revision);
    record["count"] = static_cast<qint64>(items.size());
    record["observed_at_ms"] = static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    if (upstream) record["latest_observation"] = jsonqt::jstr(revision);
    const Object payload = {{"items", items}, {"history", std::move(history)}};
    const auto compressed = qCompress(jsonqt::toJsonBytes(payload), 1);
    require(!compressed.isEmpty(), "Unable to encode playlist");
    sql::write(db, "INSERT INTO versions(id,revision,summary,items) VALUES(?,?,?,?)",
               id.toStdString(), revision.toStdString(), json(record),
               md::ByteView(reinterpret_cast<const std::uint8_t *>(compressed.constData()), compressed.size()));
    sql::write(db, "UPDATE playlists SET head=CASE WHEN ? THEN ? ELSE head END,"
                   " latest=CASE WHEN ? THEN ? ELSE latest END WHERE id=?",
               advance, revision.toStdString(), upstream, revision.toStdString(), id.toStdString());
    record["items"] = items;
    return record;
}

Object strings(const Object &source, std::initializer_list<std::string_view> keys)
{
    Object result = Object::object();
    for (auto key : keys) {
        if (const Object *v = jsonqt::findField(source, key); v && v->is_string()) {
            result[std::string(key)] = *v;
        }
    }
    return result;
}

Object cleanItem(const Object &source)
{
    auto item = strings(source, {"kind", "title", "name", "artist", "album",
                                 "playable", "occurrence_key", "released", "version",
                                 "original_released", "item"});
    for (std::string_view name : {"source", "listing"}) {
        const auto ref = strings(jsonqt::fieldObject(source, name), {"service", "item", "key",
                                                                     "scope", "playable", "form"});
        if (!ref.empty()) item[std::string(name)] = ref;
    }
    auto release = strings(jsonqt::fieldObject(source, "release"), {"title"});
    if (release.empty()) {
        if (const Object *albumVal = jsonqt::findField(source, "album"); albumVal && albumVal->is_string()) {
            release["title"] = *albumVal;
        }
    }
    if (!release.empty()) item["release"] = std::move(release);
    for (std::string_view key : {"duration_ms", "added_at_ms", "track_number", "disc_number"}) {
        if (jsonqt::int64Field(source, key, 0) > 0) item[std::string(key)] = jsonqt::fieldValue(source, key);
    }
    if (const Object *playableVal = jsonqt::findField(source, "playable"); playableVal && playableVal->is_boolean())
        item["playable"] = playableVal->get<bool>() ? "playable" : "unplayable";
    if (const Object *explicitVal = jsonqt::findField(source, "explicit"); explicitVal && explicitVal->is_boolean())
        item["explicit"] = *explicitVal;
    return item;
}

Array localItems(const Array &items, const Array &base)
{
    QSet<QString> known, used;
    if (base.is_array()) {
        for (const auto &v : base) known.insert(jsonqt::qstr(v, "occurrence_id"));
    }
    Array result = Array::array();
    if (!items.is_array()) return result;
    for (const auto &input : items) {
        auto row = cleanItem(input);
        // Independent copies retain each source account for fresh admission.
        for (std::string_view name : {"source_extension", "source_account", "source_generation", "queue_source", "artwork_receipt"}) {
            if (const Object *v = jsonqt::findField(input, name)) row[std::string(name)] = *v;
        }
        require(!row.empty(), "Invalid local playlist row");
        auto id = jsonqt::qstr(input, "occurrence_id");
        if (!known.contains(id) || used.contains(id)) id = mint("occurrence");
        used.insert(id);
        row["occurrence_id"] = jsonqt::jstr(id);
        result.push_back(std::move(row));
    }
    return result;
}

QString occurrenceIdentity(const Object &row)
{
    const auto key = jsonqt::qstr(row, "occurrence_key");
    if (key.isEmpty()) return {};
    const auto source = jsonqt::fieldObject(row, "source");
    return jsonqt::toJsonQString(Array::array({
        jsonqt::jstr(key),
        jsonqt::fieldValue(source, "service"),
        jsonqt::fieldValue(source, "item"),
        jsonqt::fieldValue(source, "key"),
    }));
}

Array observedItems(const Array &rows, const Object &current, const Object &last, const Array &prefix,
                    const Object &record)
{
    QHash<QString, Object> known;
    for (const auto &base : {current, last}) {
        if (jsonqt::boolField(base, "local", false)) continue;
        for (const auto &row : jsonqt::fieldArray(base, "items")) {
            auto identity = occurrenceIdentity(row);
            if (!identity.isEmpty()) known.insert(identity, row);
        }
    }
    QSet<QString> keys;
    Array result = Array::array();
    const size_t prefixSize = prefix.is_array() ? prefix.size() : 0;
    for (const auto &v : rows) {
        auto row = cleanItem(v);
        require(!row.empty(), "Invalid observed playlist row");
        row["source_extension"] = jsonqt::fieldValue(record, "extension");
        row["source_account"] = jsonqt::fieldValue(record, "account");
        row["source_generation"] = jsonqt::fieldValue(record, "generation");
        const auto key = jsonqt::qstr(row, "occurrence_key");
        require(key.isEmpty() || !keys.contains(key), "Repeated playlist occurrence key");
        keys.insert(key);
        // For unkeyed duplicates only the host-retained prefix is proof of
        // continuity. Two fresh reads at the same rank are independent.
        Object previous = Object::object();
        if (result.size() < prefixSize) {
            previous = prefix[result.size()];
            auto retained = previous;
            retained.erase("occurrence_id");
            retained.erase("artwork_receipt");
            if (!row.contains("added_at_ms")) retained.erase("added_at_ms");
            require(retained == row, "Changed playlist continuation prefix");
        } else if (!key.isEmpty()) {
            previous = known.value(occurrenceIdentity(row), Object::object());
        }
        if (!row.contains("added_at_ms") && previous.contains("added_at_ms"))
            row["added_at_ms"] = previous["added_at_ms"];
        row["occurrence_id"] = jsonqt::jstr(previous.empty() ? mint("occurrence")
                                                             : jsonqt::qstr(previous, "occurrence_id"));
        result.push_back(std::move(row));
    }
    return result;
}

Object archive(const AppPaths::Profile &profile, Object record, const Array &rows, QString *error, const QString &appendTo = {})
{
    return accessStore(profile.data, true, error, [&](const Db &db) {
        const auto service = jsonqt::qstr(record, "service");
        const auto account = jsonqt::qstr(record, "account");
        const auto key = jsonqt::qstr(record, "key");
        const auto extension = jsonqt::qstr(record, "extension");
        const auto generation = jsonqt::int64Field(record, "generation", 0);
        require(!service.isEmpty() && !account.isEmpty() && !key.isEmpty() && !extension.isEmpty()
                && generation > 0, "Missing playlist identity");
        const auto connection = jsonqt::qstr(record, "connection_id");
        if (!jsonqt::boolField(record, "recovery", false)) {
            // Generations increase within a connection. Returning to an account
            // can mint a new connection at generation one.
            require(!connection.isEmpty(), "Missing playlist connection");
            db.exec("CREATE TABLE IF NOT EXISTS observed_connections("
                    " extension TEXT,connection TEXT,account TEXT,generation INTEGER,PRIMARY KEY(extension,connection))");
            sql::write(db, "INSERT INTO observed_connections VALUES(?,?,?,?) ON CONFLICT(extension,connection)"
                       " DO UPDATE SET generation=excluded.generation WHERE account=excluded.account"
                       " AND generation<=excluded.generation",
                       extension.toStdString(), connection.toStdString(), account.toStdString(), generation);
            require(sqlite3_changes(db.get()) == 1, "Stale playlist connection");
        }
        auto id = findId(db, service, account, key);
        Object current = Object::object(), last = Object::object(), lastHistory = Object::object();
        if (id.isEmpty()) {
            id = mint("playlist");
            sql::write(db, "INSERT INTO playlists(id,service,account,key,extension,generation) VALUES(?,?,?,?,?,?)",
                       id.toStdString(), service.toStdString(), account.toStdString(), key.toStdString(),
                       extension.toStdString(), generation);
        } else {
            sql::write(db, "UPDATE playlists SET generation=? WHERE id=? AND extension=?",
                       generation, id.toStdString(), extension.toStdString());
            require(sqlite3_changes(db.get()) == 1, "Conflicting playlist provider");
            current = fetch(db, id, {}, &lastHistory);
            require(!current.empty(), "Missing saved playlist revision");
            const auto latest = jsonqt::qstr(current, "latest_observation");
            last = latest == jsonqt::qstr(current, "revision") ? current : fetch(db, id, latest, &lastHistory);
        }
        Array prefix = Array::array();
        if (!appendTo.isEmpty()) {
            const auto parent = jsonqt::qstr(last, "revision") == appendTo ? last : fetch(db, id, appendTo);
            prefix = jsonqt::fieldArray(parent, "items");
            require(!parent.empty() && !jsonqt::boolField(parent, "local", false)
                    && !jsonqt::boolField(parent, "recovery", false)
                    && jsonqt::qstr(parent, "connection_id") == connection
                    && jsonqt::int64Field(parent, "generation", 0) == generation
                    && prefix.size() <= rows.size(),
                    "Invalid playlist continuation");
        }
        auto items = observedItems(rows, current, last, prefix, record);
        ObservedArtwork::capture(profile, db, rows, items, prefix);
        record["id"] = jsonqt::jstr(id);
        record["local"] = false;
        record["independent"] = false;
        // A shorter, uncounted terminal response cannot prove a deletion.
        const Object *totalPtr = jsonqt::findField(record, "total_count");
        if ((!totalPtr || !totalPtr->is_number()) && static_cast<qint64>(rows.size()) < jsonqt::int64Field(current, "count", 0))
            record["complete"] = false;
        const bool advance = current.empty() || (!jsonqt::boolField(current, "local", false)
            && !jsonqt::boolField(record, "recovery", false) && !jsonqt::boolField(record, "verified_readback", false)
            && (jsonqt::boolField(record, "complete", false) || (!jsonqt::boolField(current, "complete", false)
                && static_cast<qint64>(rows.size()) >= jsonqt::int64Field(current, "count", 0))));
        // Retain explicit recovery points even when the upstream revision
        // matches the latest passive observation.
        const auto matches = [&](const Object &saved) {
            for (auto it = record.begin(); it != record.end(); ++it) {
                // A partial result still anchors a connection-bound cursor.
                if (jsonqt::boolField(record, "complete", false)
                    && (it.key() == "connection_id" || it.key() == "generation"))
                    continue;
                if (jsonqt::fieldValue(saved, it.key()) != it.value()) return false;
            }
            return !jsonqt::boolField(saved, "recovery", false);
        };
        const auto sameItems = [&](const Object &saved, bool repeat) {
            const auto prior = jsonqt::fieldArray(saved, "items");
            if (prior.size() != items.size()) return false;
            // An exact repeat of an entire result is a no-op. Never transfer
            // unkeyed IDs by rank into a changed result or another cursor chain.
            for (size_t i = 0; i < items.size(); ++i) {
                auto old = prior[i];
                auto row = items[i];
                if (old == row) continue;
                old.erase("source_generation");
                row.erase("source_generation");
                if (repeat && jsonqt::qstr(row, "occurrence_key").isEmpty()
                    && jsonqt::qstr(lastHistory, "parent") == appendTo) {
                    old.erase("occurrence_id");
                    row.erase("occurrence_id");
                }
                if (old != row) return false;
            }
            return true;
        };
        const bool sameBoundary = jsonqt::fieldValue(current, "revision") == jsonqt::fieldValue(last, "revision")
            || jsonqt::fieldValue(current, "revision") == jsonqt::fieldValue(lastHistory, "after");
        if (sameBoundary && !jsonqt::boolField(record, "recovery", false) && !last.empty()
            && matches(last) && sameItems(last, true)) return last;
        Array dated = Array::array();
        for (size_t i = prefix.size(); i < rows.size(); ++i)
            if (jsonqt::int64Field(rows[i], "added_at_ms", 0) > 0) dated.push_back(static_cast<qint64>(i));
        // A full confirmation following a short read updates the observation
        // pointer but cannot be an edit of an already identical saved order.
        const bool confirmed = advance && matches(current) && sameItems(current, false);
        return save(db, record, items, advance && !confirmed, true, current,
                    Object{{"parent", jsonqt::jstr(appendTo)}, {"dated", std::move(dated)}});
    }, Object::object());
}

Object metadata(const QString &extension, const QString &account, qint64 generation, const Object &root,
                const QString &kind, const QString &ordering, qint64 total, bool complete)
{
    const auto ref = jsonqt::fieldObject(root, "source");
    auto title = jsonqt::qstr(root, "title");
    if (title.isEmpty()) title = jsonqt::qstr(root, "name");
    if (title.isEmpty()) title = jsonqt::qstr(ref, "key");
    Object res = {
        {"extension", jsonqt::jstr(extension)},
        {"account", jsonqt::jstr(account)},
        {"generation", generation},
        {"service", jsonqt::jstr(jsonqt::qstr(ref, "service"))},
        {"key", jsonqt::jstr(jsonqt::qstr(ref, "key"))},
        {"title", jsonqt::jstr(title)},
        {"collection_kind", jsonqt::jstr(kind)},
        {"ordering", jsonqt::jstr(ordering)},
        {"complete", complete},
        {"total_count", total < 0 ? Object(nullptr) : Object(total)},
        {"item", root},
    };
    return res;
}
} // namespace

Array ObservedPlaylists::list(QString *error) const
{
    return accessStore(m_profile.data, false, error, [](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM playlists p JOIN versions v ON p.head=v.revision"
                         " ORDER BY p.service,p.account,v.seq DESC");
        Array result = Array::array();
        while (q.next()) result.push_back(summary(q));
        return result;
    }, Array::array());
}

Array ObservedPlaylists::history(const QString &id, QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM versions v JOIN playlists p USING(id)"
                         " WHERE id=? ORDER BY v.seq DESC", id.toStdString());
        Array result = Array::array();
        while (q.next()) result.push_back(summary(q));
        return result;
    }, Array::array());
}

Object ObservedPlaylists::read(const QString &id, const QString &revision, QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) { return fetch(db, id, revision); }, Object::object());
}

Object ObservedPlaylists::lookup(const QString &service, const QString &account, const QString &key,
                                 QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        return fetch(db, findId(db, service, account, key));
    }, Object::object());
}

QVector<ObservedPlaylists::ArtworkReceipt> ObservedPlaylists::readArtworkReceipts(
    const Array &items, QString *error) const
{
    if (!items.is_array()) return {};
    bool anyToken = false;
    for (const auto &v : items) {
        if (!jsonqt::qstr(v, "artwork_receipt").isEmpty()) {
            anyToken = true;
            break;
        }
    }
    if (!anyToken) return {};
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        QVector<ArtworkReceipt> out(static_cast<qsizetype>(items.size()));
        if (sql::pragma(db, "SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='observed_artwork'") == 0) {
            return out;
        }
        const auto isValidSha256 = [](const QString &value) {
            if (value.size() != 64) return false;
            for (const QChar c : value) {
                const ushort u = c.unicode();
                if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f'))) return false;
            }
            return true;
        };
        QHash<QString, Object> parsed;
        for (size_t i = 0; i < items.size(); ++i) {
            const auto &row = items[i];
            const auto token = jsonqt::qstr(row, "artwork_receipt");
            if (token.isEmpty()) continue;
            if (!parsed.contains(token)) {
                sql::Query q(db, "SELECT passage FROM observed_artwork WHERE token=?", token.toStdString());
                Object saved = Object::object();
                if (q.next()) {
                    const auto raw = QByteArray(q.text(0).data(), qsizetype(q.text(0).size()));
                    if (ObservedArtwork::digest(raw) == token) {
                        if (auto doc = jsonqt::parseJsonObject(raw)) saved = std::move(*doc);
                    }
                }
                parsed.insert(token, std::move(saved));
            }
            const auto saved = parsed.value(token, Object::object());
            if (saved.empty() || jsonqt::fieldValue(saved, "owner") != ObservedArtwork::coordinate(row)) continue;
            const auto state = jsonqt::qstr(saved, "state");
            if (state != "matched"_L1 && state != "pending"_L1) continue;
            ArtworkReceipt receipt;
            receipt.recordingId = jsonqt::qstr(saved, "recording");
            if (saved.contains("listing")) {
                try {
                    const auto listing = ObservedArtwork::unpack(saved["listing"]);
                    receipt.listingId = QString::fromUtf8(md::textMember(listing, "id"));
                } catch (const md::CodecError &) {
                }
            }
            const auto digest = jsonqt::qstr(saved, "digest").toLower();
            if (isValidSha256(digest)) receipt.sha256 = digest;
            out[static_cast<qsizetype>(i)] = std::move(receipt);
        }
        return out;
    });
}

Object ObservedPlaylists::observe(const Object &result, QString *error, const QString &appendTo) const
{
    const auto root = cleanItem(jsonqt::fieldObject(result, "item"));
    const Object *itemsPtr = jsonqt::findField(result, "items");
    const Object *hasMorePtr = jsonqt::findField(result, "has_more");
    if (jsonqt::qstr(result, "kind") != "item"_L1 || jsonqt::qstr(root, "kind") != "playlist"_L1
        || !itemsPtr || !itemsPtr->is_array() || !hasMorePtr || !hasMorePtr->is_boolean()) {
        if (error) *error = u"Expected a playlist detail"_s;
        return Object::object();
    }
    const auto session = jsonqt::fieldObject(result, "session");
    const auto &items = *itemsPtr;
    const auto total = jsonqt::int64Field(result, "total_count", -1);
    auto kind = jsonqt::qstr(result, "collection_kind");
    if (jsonqt::boolField(result, "detail_dynamic", false)) kind = u"generated"_s;
    if (kind != "finite"_L1 && kind != "generated"_L1) kind = u"unknown"_s;
    const bool complete = kind == "finite"_L1 && !hasMorePtr->get<bool>()
        && jsonqt::qstr(result, "next_cursor").isEmpty()
        && (total < 0 || total == static_cast<qint64>(items.size()));
    auto record = metadata(jsonqt::qstr(session, "extension_id"), jsonqt::qstr(result, "account_pin"),
                   jsonqt::int64Field(session, "connection_generation", 0), root, kind, jsonqt::qstr(result, "ordering"),
                   total, complete);
    record["connection_id"] = jsonqt::fieldValue(session, "connection_id");
    return archive(m_profile, record, items, error, appendTo);
}

Object ObservedPlaylists::commit(const QString &id, const QString &expectedRevision, const Array &items,
                                 QString *error, const QString &title) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto base = fetch(db, id);
        auto current = base;
        require(!expectedRevision.isEmpty() && jsonqt::qstr(current, "revision") == expectedRevision,
                "Playlist revision changed");
        auto rows = localItems(items, jsonqt::fieldArray(current, "items"));
        if (rows == jsonqt::fieldArray(current, "items")
            && (title.isEmpty() || title == jsonqt::qstr(current, "title")))
            return current;
        current["local"] = true;
        current.erase("recovery");
        current.erase("provider_revision");
        current["base_revision"] = jsonqt::jstr(expectedRevision);
        current["total_count"] = jsonqt::boolField(current, "complete", false)
            ? Object(static_cast<qint64>(items.size())) : Object(nullptr);
        if (!title.isEmpty()) {
            require(!title.trimmed().isEmpty(), "Playlist name required");
            current["title"] = jsonqt::jstr(title);
            auto root = jsonqt::fieldObject(current, "item");
            root["title"] = jsonqt::jstr(title);
            current["item"] = std::move(root);
        }
        return save(db, current, rows, true, false, base);
    }, Object::object());
}

Object ObservedPlaylists::fork(const QString &title, const Array &items, QString *error,
                               bool captureArtwork) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        require(!title.trimmed().isEmpty(), "Playlist name required");
        const auto id = mint("playlist");
        const Object root = {{"kind", "playlist"}, {"title", jsonqt::jstr(title)}, {"source", Object::object()}};
        auto record = metadata({}, {}, 0, root, u"finite"_s, u"manual"_s,
                               static_cast<qint64>(items.is_array() ? items.size() : 0), true);
        record["id"] = jsonqt::jstr(id);
        record["local"] = true;
        record["independent"] = true;
        record["latest_observation"] = "";
        sql::write(db, "INSERT INTO playlists(id) VALUES(?)", id.toStdString());
        auto rows = localItems(items, Array::array());
        if (captureArtwork) {
            ObservedArtwork::capture(m_profile, db, items, rows, Array::array());
        }
        return save(db, record, rows, true, false);
    }, Object::object());
}

Object ObservedPlaylists::follow(const QString &id, const QString &head, const QString &observation,
                                 QString *error) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto current = fetch(db, id);
        require(!head.isEmpty() && !observation.isEmpty() && jsonqt::qstr(current, "revision") == head
                && jsonqt::boolField(current, "local", false) && !jsonqt::boolField(current, "independent", false)
                && jsonqt::qstr(current, "latest_observation") == observation, "Playlist changed. Review again.");
        auto latest = fetch(db, id, observation);
        require(jsonqt::boolField(latest, "complete", false) && jsonqt::qstr(latest, "collection_kind") == "finite"_L1
                && !jsonqt::boolField(latest, "recovery", false) && !jsonqt::boolField(latest, "local", false),
                "Open the service playlist and finish loading it before following");
        for (std::string_view key : {"account", "extension", "service", "key"})
            require(jsonqt::fieldValue(latest, key) == jsonqt::fieldValue(current, key), "Playlist identity changed");
        latest.erase("verified_readback");
        return save(db, latest, jsonqt::fieldArray(latest, "items"), true, true, current);
    }, Object::object());
}

Object ObservedPlaylists::preserveRemote(const QString &extension, const QString &account,
    qint64 generation, const QString &service, const ExtensionPlaylistDetail &detail, QString *error, const QString &verifiedConnection) const
{
    if (!detail.complete || detail.collectionKind != "finite"_L1 || detail.revision.isEmpty()
        || !detail.nextCursor.isEmpty() || (detail.totalCount >= 0 && detail.totalCount != detail.items.size())) {
        if (error) *error = u"Recovery requires a complete finite playlist and revision"_s;
        return Object::object();
    }
    const auto reference = [&](std::string_view type, const QString &key) {
        return Object{{"service", jsonqt::jstr(service)}, {"item", std::string(type)}, {"key", jsonqt::jstr(key)}};
    };
    Object root = {{"kind", "playlist"}, {"title", jsonqt::jstr(detail.title)},
                   {"source", reference("playlist", detail.playlistId)}};
    auto record = metadata(extension, account, generation, root, detail.collectionKind,
                           detail.ordering, detail.items.size(), true);
    record["provider_revision"] = jsonqt::jstr(detail.revision);
    if (verifiedConnection.isEmpty()) record["recovery"] = true;
    else {
        record["verified_readback"] = true;
        record["connection_id"] = jsonqt::jstr(verifiedConnection);
    }
    Array items = Array::array();
    for (const auto &entry : detail.items) {
        const auto &track = entry.track;
        Object item = {
            {"kind", "track"},
            {"source", reference("track", entry.item)},
            {"item", jsonqt::jstr(entry.item)},
            {"occurrence_key", jsonqt::jstr(entry.occurrenceKey)},
            {"title", jsonqt::jstr(track.title)},
            {"artist", jsonqt::jstr(track.artistName)},
            {"album", jsonqt::jstr(track.albumTitle)},
            {"duration_ms", track.durationMs},
            {"playable", entry.item.isEmpty() ? "unplayable" : "unknown"},
        };
        if (track.extensionListing && track.extensionListing->service == service.toStdString()
            && track.extensionListing->key == entry.item.toStdString() && track.isPublicExtensionListing()) {
            item["source"]["scope"] = "public";
        }
        if (!track.extensionArtworkSha256.empty() || track.extensionArtworkProvisional) {
            Object art = {{"provisional", track.extensionArtworkProvisional}};
            if (!track.extensionArtworkSha256.empty()) art["sha256"] = track.extensionArtworkSha256;
            item["artwork"] = std::move(art);
        }
        if (entry.addedAtMs) item["added_at_ms"] = *entry.addedAtMs;
        items.push_back(std::move(item));
    }
    return archive(m_profile, record, items, error);
}

namespace {
md::Value textValue(const muzaiten::native::Json &value)
{
    return md::stringValue(value.is_string() ? value.get<std::string>() : std::string{});
}

md::Value textValue(const QString &value)
{
    return md::stringValue(value.toStdString());
}

md::Value number(qint64 value)
{
    return md::Value{std::uint64_t(value)};
}

md::Value selection(std::string_view name)
{
    md::Value::Array values;
    values.push_back(md::stringValue(name));
    return md::Value{std::move(values)};
}

md::Value portableSource(const Object &record)
{
    auto source = md::object();
    for (std::string_view field : {"service", "account", "key", "collection_kind", "ordering"}) {
        if (const auto *value = jsonqt::findField(record, field);
            value && value->is_string() && !value->get_ref<const std::string &>().empty()) {
            md::setMember(source, field, textValue(*value));
        }
    }
    md::setMember(source, "observed_at_ms", number(jsonqt::int64Field(record, "observed_at_ms", 0)));
    md::setMember(source, "complete", md::Value{jsonqt::boolField(record, "complete", false)});
    const auto total = jsonqt::int64Field(record, "total_count", -1);
    if (total >= 0) md::setMember(source, "total_count", number(total));
    return source;
}

md::Value portableOccurrence(const Object &row, qsizetype source, const ObservedArtwork::Passage &art)
{
    auto occurrence = md::object();
    const auto place = jsonqt::qstr(row, "occurrence_id");
    md::setMember(occurrence, "id", textValue(place));
    const auto recording = art.recordings.value(place);
    if (const auto listing = art.listings.value(place); !listing.isEmpty())
        md::setMember(occurrence, "bound_to", textValue(listing));
    md::setMember(occurrence, "recording", recording.isEmpty() ? md::Value{} : textValue(recording));
    md::setMember(occurrence, "status", md::stringValue(
        !recording.isEmpty() ? "resolved" : jsonqt::qstr(row, "playable") == "unplayable"_L1 ? "missing" : "unresolved"));
    auto display = md::object();
    for (std::string_view field : {"title", "artist", "album"}) {
        if (const auto *value = jsonqt::findField(row, field); value && value->is_string()) {
            md::setMember(display, field, textValue(*value));
        }
    }
    const auto releaseObj = jsonqt::fieldObject(row, "release");
    if (const auto *album = jsonqt::findField(releaseObj, "title"); album && album->is_string()) {
        md::setMember(display, "album", textValue(*album));
    }
    const auto duration = jsonqt::int64Field(row, "duration_ms", 0);
    if (duration > 0) md::setMember(display, "duration_ms", number(duration));
    md::setMember(occurrence, "display", std::move(display));
    auto passage = md::object();
    if (source >= 0) md::setMember(passage, "source", number(source));
    const auto ref = jsonqt::fieldObject(row, "source");
    for (std::string_view field : {"service", "item", "key"}) {
        if (const auto *value = jsonqt::findField(ref, field); value && value->is_string()) {
            md::setMember(passage, field, textValue(*value));
        }
    }
    for (std::string_view field : {"occurrence_key", "playable"}) {
        if (const auto *value = jsonqt::findField(row, field); value && value->is_string()) {
            md::setMember(passage, field, textValue(*value));
        }
    }
    const auto date = jsonqt::int64Field(row, "added_at_ms", 0);
    if (date > 0) md::setMember(passage, "added_at_ms", number(date));
    md::setMember(occurrence, "source", std::move(passage));
    return occurrence;
}

bool portableOrder(const QString &order)
{
    if (order == "manual"_L1 || order == "newest-first"_L1 || order == "oldest-first"_L1 || order == "top-voted"_L1) {
        return true;
    }
    const auto segments = order.split(u'.');
    if (segments.size() < 2) return false;
    for (const QString &seg : segments) {
        if (seg.isEmpty()) return false;
        const ushort first = seg.at(0).unicode();
        if (first < u'a' || first > u'z') return false;
        for (qsizetype i = 1; i < seg.size(); ++i) {
            const ushort u = seg.at(i).unicode();
            if (!((u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9') || u == u'-')) return false;
        }
    }
    return true;
}

bool isValidServiceName(const QString &value)
{
    if (value.isEmpty()) return false;
    bool needAlnum = true;
    for (const QChar c : value) {
        const ushort u = c.unicode();
        const bool isAlnum = (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
        if (isAlnum) {
            needAlnum = false;
        } else if ((u == u'.' || u == u'-') && !needAlnum) {
            needAlnum = true;
        } else {
            return false;
        }
    }
    return !needAlnum;
}

using Ranks = QHash<QString, qsizetype>;

Ranks ranks(const Order &order)
{
    Ranks result;
    for (qsizetype i = 0; i < order.size(); ++i) result.insert(order.at(i), i);
    return result;
}

// Places refer to the exported document. A run, in contrast, addresses
// consecutive ranks in the immediately preceding saved order.
md::Value encodeOrder(const Order &order, const Ranks &places, const Order &previous = {})
{
    const auto prior = ranks(previous);
    md::Value::Array result;
    for (qsizetype i = 0; i < order.size();) {
        const auto start = prior.value(order.at(i), -1);
        if (start < 0) {
            result.push_back(number(places.value(order.at(i++))));
            continue;
        }
        qsizetype length = 1;
        while (i + length < order.size() && start + length < previous.size()
               && order.at(i + length) == previous.at(start + length)) ++length;
        md::Value::Array run;
        run.push_back(number(start));
        run.push_back(number(length));
        result.push_back(md::Value{std::move(run)});
        i += length;
    }
    return md::Value{std::move(result)};
}

struct Trace {
    Object row = Object::object();
    qsizetype source = -1;
    md::Value::Array episodes, dates;
};

struct Event {
    Object summary = Object::object();
    Object evidence = Object::object();
    Order order;
    qsizetype version = -1, boundary = -1;
};

struct History {
    QList<Event> events;
    std::map<QString, Trace> traces;
    Order places, baseline;
    QString agreed;
    bool full = false;
    bool binding = false;

    bool load(const Db &db, const Object &record, bool historical);
    void write(md::DocumentWriter &writer, const Object &record, const ObservedArtwork::Passage &art);
};

bool History::load(const Db &db, const Object &record, bool historical)
{
    full = !jsonqt::boolField(record, "independent", false);
    binding = full && isValidServiceName(jsonqt::qstr(record, "service"));
    // Historical exports stop at their own insertion. The live head can also
    // carry later observations that never displaced a pinned or complete order.
    sql::Query q(db, "SELECT summary,items FROM versions WHERE id=?1 AND"
                 " (?2=0 OR seq<=(SELECT seq FROM versions WHERE revision=?3)) ORDER BY seq",
                 jsonqt::qstr(record, "id").toStdString(), historical, jsonqt::qstr(record, "revision").toStdString());
    QString head;
    qsizetype revision = -1, version = 0;
    Order saved;
    while (q.next()) {
        const auto summary = parse(q.text(0));
        Object evidence = Object::object();
        const auto rows = unpack(q.bytes(1), summary, &evidence);
        const auto cause = jsonqt::qstr(evidence, "cause");
        const bool advance = jsonqt::boolField(evidence, "advanced", false);
        if (evidence.empty() || jsonqt::qstr(evidence, "after") != head
            || (advance && cause.isEmpty())) return false;
        if (cause == "ordering"_L1) {
            const auto previous = jsonqt::qstr(evidence, "previous");
            if (!portableOrder(jsonqt::qstr(summary, "ordering"))
                || (!previous.isEmpty() && !portableOrder(previous))) return false;
        }
        const bool observed = !jsonqt::boolField(summary, "local", false);
        const auto order = identities(rows);
        events.append(Event{summary, evidence, order, observed ? version : -1, revision});
        const auto openers = jsonqt::fieldObject(evidence, "openers");
        for (qsizetype i = 0; i < static_cast<qsizetype>(rows.size()); ++i) {
            auto &trace = traces[order.at(i)];
            if (trace.row.empty() || advance) trace.row = rows[static_cast<size_t>(i)];
            if (!observed) continue;
            if (trace.source < 0) trace.source = version;
            if (trace.episodes.empty() || md::member(trace.episodes.back(), "closed")) {
                const Object *opener = jsonqt::findField(openers, jsonqt::jstr(order.at(i)));
                if (!opener || !opener->is_string()) return false;
                auto episode = md::object();
                md::setMember(episode, "id", textValue(*opener));
                md::setMember(episode, "version", number(version));
                trace.episodes.push_back(std::move(episode));
            }
        }
        if (observed) {
            for (const auto &v : jsonqt::fieldArray(evidence, "dated")) {
                const auto i = jsonqt::int64Val(v, -1);
                require(i >= 0 && i < static_cast<qint64>(rows.size()), "Damaged playlist date evidence");
                const auto date = jsonqt::int64Field(rows[static_cast<size_t>(i)], "added_at_ms", 0);
                auto &trace = traces.at(order.at(static_cast<qsizetype>(i)));
                auto entry = md::object();
                md::setMember(entry, "episode", number(qsizetype(trace.episodes.size()) - 1));
                md::setMember(entry, "version", number(version));
                md::setMember(entry, "position", number(i + 1));
                md::setMember(entry, "text", md::stringValue(std::to_string(date)));
                md::setMember(entry, "utc", number(date));
                trace.dates.push_back(std::move(entry));
            }
            ++version;
        }
        if (!advance) continue;
        head = jsonqt::qstr(summary, "revision");
        ++revision;
        if (full) {
            const QSet<QString> current(order.begin(), order.end());
            for (const auto &place : std::as_const(saved)) {
                if (current.contains(place)) continue;
                auto &episodes = traces.at(place).episodes;
                if (episodes.empty()) return false;
                md::setMember(episodes.back(), "closed", number(revision));
            }
            if (observed) {
                baseline = order;
                agreed = jsonqt::boolField(summary, "complete", false) ? head : QString{};
            }
        }
        saved = order;
    }
    if (head != jsonqt::qstr(record, "revision")) return false;
    places = saved;
    const QSet<QString> current(saved.begin(), saved.end());
    for (const auto &[id, trace] : traces)
        if (!current.contains(id)) places.append(id);
    return true;
}

void History::write(md::DocumentWriter &writer, const Object &record, const ObservedArtwork::Passage &art)
{
    using enum md::RecordKind;
    const auto add = [&](md::RecordKind kind, md::Value value) { writer.add(kind, md::encodeNamed(kind, value)); };
    const auto indexes = ranks(places);
    const auto recordCount = jsonqt::int64Field(record, "count", 0);
    for (qsizetype i = 0; i < places.size(); ++i) {
        const auto &trace = traces.at(places.at(i));
        add(i < recordCount ? Occurrence : Former, portableOccurrence(trace.row, trace.source, art));
    }
    for (const auto &event : events) {
        if (event.version < 0) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(jsonqt::fieldValue(event.evidence, "version")));
        md::setMember(body, "at", number(jsonqt::int64Field(event.summary, "observed_at_ms", 0)));
        md::setMember(body, "observed", encodeOrder(event.order, indexes));
        if (event.boundary >= 0) md::setMember(body, "after_revision", number(event.boundary));
        md::Value::Array sources;
        sources.push_back(number(event.version));
        md::setMember(body, "sources", md::Value{std::move(sources)});
        add(Version, std::move(body));
    }
    Order previous;
    qsizetype proposal = 0;
    for (const auto &event : events) {
        const auto &data = event.evidence;
        if (!jsonqt::boolField(data, "advanced", false)) continue;
        const auto cause = jsonqt::qstr(data, "cause");
        auto body = md::object();
        md::setMember(body, "id", textValue(jsonqt::fieldValue(event.summary, "revision")));
        md::setMember(body, "at", number(jsonqt::int64Field(event.summary, "observed_at_ms", 0)));
        md::setMember(body, "order", encodeOrder(event.order, indexes, previous));
        md::setMember(body, "cause", textValue(cause));
        if (cause == "apply"_L1 || cause == "first-source-version"_L1)
            md::setMember(body, "version", number(event.version));
        if (cause == "apply"_L1) md::setMember(body, "proposal", number(proposal++));
        if (cause == "reorder"_L1) md::setMember(body, "sort", md::stringValue("org.muzaiten.manual"));
        if (cause == "remove"_L1) md::setMember(body, "occurrence", number(indexes.value(jsonqt::qstr(data, "removed"))));
        if (cause == "ordering"_L1) {
            md::setMember(body, "ordering", textValue(jsonqt::fieldValue(event.summary, "ordering")));
            const auto prevOrder = jsonqt::qstr(data, "previous");
            md::setMember(body, "previous", prevOrder.isEmpty() ? md::Value{} : textValue(prevOrder));
        }
        add(Revision, std::move(body));
        previous = event.order;
    }
    if (!full) return;
    for (qsizetype i = 0; i < places.size(); ++i) {
        auto &trace = traces.at(places.at(i));
        auto body = md::object();
        md::setMember(body, "occurrence", number(i));
        md::setMember(body, "episodes", md::Value{std::move(trace.episodes)});
        if (!trace.dates.empty()) md::setMember(body, "added_at", md::Value{std::move(trace.dates)});
        add(Trace, std::move(body));
    }
    auto base = md::object();
    md::setMember(base, "order", encodeOrder(baseline, indexes));
    add(Baseline, std::move(base));
    for (const auto &event : events) {
        if (!jsonqt::hasField(event.evidence, "proposal")) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(jsonqt::fieldValue(event.evidence, "proposal")));
        md::setMember(body, "version", number(event.version));
        md::setMember(body, "base", number(event.boundary));
        md::Value::Array delta;
        for (const auto &change : jsonqt::fieldArray(event.evidence, "changes")) {
            auto item = md::object();
            md::setMember(item, "kind", textValue(jsonqt::fieldValue(change, "kind")));
            md::setMember(item, "occurrence", number(indexes.value(jsonqt::qstr(change, "id"))));
            if (jsonqt::hasField(change, "below"))
                md::setMember(item, "below", number(indexes.value(jsonqt::qstr(change, "below"))));
            md::setMember(item, "applied", number(event.boundary + 1));
            delta.push_back(std::move(item));
        }
        md::setMember(body, "changes", md::Value{std::move(delta)});
        add(Proposal, std::move(body));
    }
    if (binding) {
        auto body = md::object();
        for (std::string_view field : {"service", "account", "key"})
            md::setMember(body, field, textValue(jsonqt::fieldValue(record, field)));
        if (!agreed.isEmpty()) md::setMember(body, "baseline_revision", textValue(agreed));
        add(Binding, std::move(body));
    }
}
} // namespace

Object ObservedPlaylists::exportMzt(const QString &id, const QString &revision, QString *error, bool sharing,
                                    bool includePersonal, const QString &file) const
{
    if (!file.isEmpty() && revision.isEmpty()) {
        if (error) *error = u"Choose a saved revision for file export."_s;
        return Object::object();
    }
    History history;
    ObservedArtwork::Passage art;
    bool selected = false;
    const auto record = accessStore(m_profile.data, false, error, [&](const Db &db) {
        const auto target = fetch(db, id, revision);
        if (!target.empty()) {
            selected = !sharing && history.load(db, target, !revision.isEmpty());
            art.select(db, m_profile, jsonqt::fieldArray(target, "items"), sharing, includePersonal);
        }
        return target;
    }, Object::object());
    if (record.empty()) return Object::object();
    try {
        auto header = md::object();
        md::setMember(header, "format", md::stringValue("mzt"));
        md::setMember(header, "version", number(1));
        md::setMember(header, "draft", number(6));
        md::setMember(header, "profile", md::stringValue("private"));
        md::setMember(header, "kind", md::stringValue("playlist"));
        md::setMember(header, "playlist", textValue(jsonqt::fieldValue(record, "id")));
        md::setMember(header, "revision", textValue(jsonqt::fieldValue(record, "revision")));
        md::setMember(header, "name", textValue(jsonqt::fieldValue(record, "title")));
        md::setMember(header, "updated_at", number(jsonqt::int64Field(record, "observed_at_ms", 0)));
        Array losses = Array::array();
        md::Value::Array sources;
        if (selected) {
            md::setMember(header, "history", md::stringValue(history.full ? "full" : "orders"));
            for (const auto &event : std::as_const(history.events))
                if (event.version >= 0) sources.push_back(portableSource(event.summary));
            if (history.full && !history.binding) losses.push_back("binding-omitted");
        } else {
            losses.push_back("history-omitted");
            if (!jsonqt::boolField(record, "local", false)) sources.push_back(portableSource(record));
        }
        if (!sources.empty()) md::setMember(header, "sources", md::Value{std::move(sources)});
        if (!jsonqt::boolField(record, "complete", false)) md::setMember(header, "partial", selection("observed-segment"));
        const auto ordering = jsonqt::qstr(record, "ordering");
        if (portableOrder(ordering))
            md::setMember(header, "ordering", textValue(ordering));
        else if (!ordering.isEmpty()) losses.push_back("ordering-omitted");
        for (std::string_view field : {"unbound", "pending", "ambiguous", "excluded"})
            if (jsonqt::int64Field(art.counts, field, 0) > 0)
                losses.push_back(std::string("artwork-") + std::string(field));
        md::Value::Array names;
        for (const auto &name : losses) names.push_back(textValue(name));
        md::setMember(header, "losses", md::Value{std::move(names)});
        std::stringstream buffer;
        md::DocumentWriter writer(buffer, md::Carrier::Mzt);
        md::TransformContext context({});
        md::TransformRecords records(&context.memory);
        for (const auto &[key, body] : art.records)
            records.emplace_back(key.first, body, &context.memory);
        if (!selected) {
            const bool isLocal = jsonqt::boolField(record, "local", false);
            for (const auto &v : jsonqt::fieldArray(record, "items")) {
                auto occurrence = portableOccurrence(v, isLocal ? -1 : 0, art);
                if (sharing && !includePersonal) md::setMember(occurrence, "display", md::object());
                records.emplace_back(md::RecordKind::Occurrence,
                    md::encodeNamed(md::RecordKind::Occurrence, occurrence), &context.memory);
            }
        }
        if (sharing)
            md::projectSharingRecords(md::Carrier::Mzt, header, records, {includePersonal}, md::ExportNames(&context.memory), context);
        writer.add(md::RecordKind::Header, md::encodeNamed(md::RecordKind::Header, header));
        for (const auto &entry : records) writer.add(entry.kind, entry.bytes);
        if (selected) history.write(writer, record, art);
        writer.finish();
        (void)md::readDocument(buffer);
        const auto bytes = QByteArray::fromStdString(buffer.str());
        // Leave room for the IPC envelope and out-of-order replies.
        if (file.isEmpty() && bytes.size() > 768 * 1024) {
            if (error) *error = u"Choose a saved revision and a new .mzt file for this large playlist."_s;
            return Object::object();
        }
        Object out = {
            {"mzt_base64", jsonqt::jstr(bytes.toBase64())},
            {"losses", std::move(losses)},
            {"coverage", art.counts},
        };
        if (!file.isEmpty()) {
            if (!ObservedExport::publish(out, file)) {
                if (error) *error = u"Choose a new absolute .mzt path in an existing writable folder."_s;
                return Object::object();
            }
            out.erase("mzt_base64");
            out["written"] = true;
        }
        return out;
    } catch (const md::CodecError &e) {
        if (error) *error = QString::fromUtf8(e.what());
        return Object::object();
    }
}
