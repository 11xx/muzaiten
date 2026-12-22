#include "runtime/ObservedPlaylists.h"

#include "domain/CoreSql.h"
#include "extensions/ExtensionTypes.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "runtime/ObservedArtwork.h"
#include "runtime/ObservedExport.h"

#include <QJsonDocument>
#include <QSet>

#include <chrono>
#include <map>
#include <sstream>

namespace {
namespace sql = muzaiten::domain::detail;
namespace md = muzaiten::musicdata;
using Db = sql::Database;
using Object = QJsonObject;
using Array = QJsonArray;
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
    return QJsonDocument(record).toJson(QJsonDocument::Compact).toStdString();
}

Object parse(std::string_view bytes)
{
    auto doc = QJsonDocument::fromJson(QByteArray::fromRawData(bytes.data(), qsizetype(bytes.size())));
    require(doc.isObject(), "Damaged playlist record");
    return doc.object();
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
auto accessStore(const QString &data, bool write, QString *error, F call) -> decltype(call(std::declval<const Db &>()))
{
    using Result = decltype(call(std::declval<const Db &>()));
    if (error) error->clear();
    const auto result = sql::storeResult([&]() -> Result {
        require(data.startsWith(u'/'), "Missing playlist data directory");
        const auto root = StorePaths::resolvedPath(data);
        const auto path = root / "observed-playlists.sqlite";
        StorePaths::checkDatabase(QString::fromUtf8(path.c_str()), root, true);
        if (!sql::privateFileExists(path)) {
            if (!write) return {};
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
        return {};
    }
    return *result;
}

Object summary(const sql::Query &query)
{
    auto record = parse(query.text(0));
    record.insert("latest_observation"_L1, QString::fromUtf8(query.text(1)));
    return record;
}

// The compressed payload keeps history evidence private and out of list queries.
// Schema 1 arrays contain neither observation boundaries nor control identities.
Array unpack(md::ByteView raw, const Object &record, Object *history)
{
    const auto doc = QJsonDocument::fromJson(qUncompress(raw.data(), qsizetype(raw.size())));
    const auto payload = doc.object();
    const auto rows = doc.isArray() ? QJsonValue(doc.array()) : payload["items"_L1];
    require(rows.isArray() && rows.toArray().size() == record["count"_L1].toInteger(-1), "Damaged playlist contents");
    if (history) *history = payload["history"_L1].toObject();
    return rows.toArray();
}

Object fetch(const Db &db, const QString &id, const QString &revision = {}, Object *history = nullptr)
{
    sql::Query q(db, "SELECT v.summary,p.latest,v.items FROM playlists p JOIN versions v ON v.id=p.id"
                     " AND v.revision=coalesce(nullif(?2,''),p.head) WHERE p.id=?1",
                 id.toStdString(), revision.toStdString());
    if (!q.next()) return {};
    auto record = summary(q);
    record.insert("items"_L1, unpack(q.bytes(2), record, history));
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
    for (const auto &v : items) result.append(v.toObject()["occurrence_id"_L1].toString());
    return result;
}

// An accepted upstream replacement applies exactly the differences against
// the saved order. Absence requires a complete reading. Compare relative order
// among survivors so insertions and removals alone never imply moves.
Array changes(const Order &base, const Order &next, bool complete)
{
    const QSet<QString> before(base.begin(), base.end()), after(next.begin(), next.end());
    Array result;
    Order survivors;
    for (const auto &id : base) {
        if (after.contains(id)) survivors.append(id);
        else if (!complete) return {};
        else result.append(Object{{"kind"_L1, "absence"_L1}, {"id"_L1, id}});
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
            Object change{{"kind"_L1, added ? "addition"_L1 : "move"_L1}, {"id"_L1, id}};
            if (!previous.isEmpty()) change.insert("below"_L1, previous);
            result.append(change);
        }
        previous = id;
    }
    return result;
}

Object save(const Db &db, Object record, const Array &items, bool advance, bool upstream,
            const Object &current = {}, Object history = {})
{
    const auto before = identities(current["items"_L1].toArray());
    const auto after = identities(items);
    history.insert("advanced"_L1, advance);
    history.insert("after"_L1, current["revision"_L1].toString());
    if (upstream) {
        history.insert("version"_L1, mint("version"));
        Object openers;
        const QSet<QString> saved(before.begin(), before.end());
        for (const auto &place : after)
            if (!saved.contains(place)) openers.insert(place, mint("episode"));
        history.insert("openers"_L1, openers);
    }
    if (current.isEmpty()) {
        history.insert("cause"_L1, upstream ? "first-source-version"_L1 : "snapshot"_L1);
    } else if (advance && upstream) {
        const auto delta = changes(before, after, record["complete"_L1].toBool());
        if (!delta.isEmpty() && current["ordering"_L1] == record["ordering"_L1]) {
            history.insert("cause"_L1, "apply"_L1);
            history.insert("proposal"_L1, mint("proposal"));
            history.insert("changes"_L1, delta);
        } else if (before == after && current["ordering"_L1] != record["ordering"_L1]) {
            history.insert("cause"_L1, "ordering"_L1);
            history.insert("previous"_L1, current["ordering"_L1]);
        }
    } else if (advance && before != after) {
        const QSet<QString> retained(after.begin(), after.end());
        auto remaining = before;
        remaining.removeIf([&](const QString &entry) { return !retained.contains(entry); });
        if (remaining == after && before.size() == after.size() + 1) {
            history.insert("cause"_L1, "remove"_L1);
            for (const auto &entry : before)
                if (!retained.contains(entry)) history.insert("removed"_L1, entry);
        } else if (before.size() == after.size() && remaining.size() == before.size()) {
            history.insert("cause"_L1, "reorder"_L1);
        }
    }
    const QString id = record["id"_L1].toString();
    const QString revision = mint("revision");
    record.remove("items"_L1);
    record.insert("revision"_L1, revision);
    record.insert("count"_L1, items.size());
    record.insert("observed_at_ms"_L1, static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
    if (upstream) record.insert("latest_observation"_L1, revision);
    const Object payload{{"items"_L1, items}, {"history"_L1, history}};
    const auto compressed = qCompress(QJsonDocument(payload).toJson(QJsonDocument::Compact), 1);
    require(!compressed.isEmpty(), "Unable to encode playlist");
    sql::write(db, "INSERT INTO versions(id,revision,summary,items) VALUES(?,?,?,?)",
               id.toStdString(), revision.toStdString(), json(record),
               md::ByteView(reinterpret_cast<const std::uint8_t *>(compressed.constData()), compressed.size()));
    sql::write(db, "UPDATE playlists SET head=CASE WHEN ? THEN ? ELSE head END,"
                   " latest=CASE WHEN ? THEN ? ELSE latest END WHERE id=?",
               advance, revision.toStdString(), upstream, revision.toStdString(), id.toStdString());
    record.insert("items"_L1, items);
    return record;
}

Object strings(const Object &source, std::initializer_list<QLatin1StringView> keys)
{
    Object result;
    for (auto key : keys) {
        if (source[key].isString()) result.insert(key, source[key]);
    }
    return result;
}

Object cleanItem(const Object &source)
{
    auto item = strings(source, {"kind"_L1, "title"_L1, "name"_L1, "artist"_L1, "album"_L1,
                                 "playable"_L1, "occurrence_key"_L1, "released"_L1, "version"_L1,
                                 "original_released"_L1, "item"_L1});
    for (const auto name : {"source"_L1, "listing"_L1}) {
        const auto ref = strings(source[name].toObject(), {"service"_L1, "item"_L1, "key"_L1,
                                                          "scope"_L1, "playable"_L1, "form"_L1});
        if (!ref.isEmpty()) item.insert(name, ref);
    }
    auto release = strings(source["release"_L1].toObject(), {"title"_L1});
    if (release.isEmpty() && source["album"_L1].isString()) release.insert("title"_L1, source["album"_L1]);
    if (!release.isEmpty()) item.insert("release"_L1, release);
    for (auto key : {"duration_ms"_L1, "added_at_ms"_L1, "track_number"_L1, "disc_number"_L1}) {
        if (source[key].toInteger() > 0) item.insert(key, source[key]);
    }
    if (source["playable"_L1].isBool())
        item.insert("playable"_L1, source["playable"_L1].toBool() ? "playable"_L1 : "unplayable"_L1);
    if (source["explicit"_L1].isBool()) item.insert("explicit"_L1, source["explicit"_L1]);
    return item;
}

Array localItems(const Array &items, const Array &base)
{
    QSet<QString> known, used;
    for (const auto &v : base) known.insert(v.toObject()["occurrence_id"_L1].toString());
    Array result;
    for (const auto &v : items) {
        const auto input = v.toObject();
        auto row = cleanItem(input);
        // Independent copies retain each source account for fresh admission.
        for (const auto name : {"source_extension"_L1, "source_account"_L1, "source_generation"_L1, "queue_source"_L1, "artwork_receipt"_L1})
            if (input.contains(name)) row.insert(name, input[name]);
        require(!row.isEmpty(), "Invalid local playlist row");
        auto id = input["occurrence_id"_L1].toString();
        if (!known.contains(id) || used.contains(id)) id = mint("occurrence");
        used.insert(id);
        row.insert("occurrence_id"_L1, id);
        result.append(row);
    }
    return result;
}

QString occurrenceIdentity(const Object &row)
{
    const auto key = row["occurrence_key"_L1].toString();
    if (key.isEmpty()) return {};
    const auto source = row["source"_L1].toObject();
    return QString::fromUtf8(QJsonDocument(Array{key, source["service"_L1], source["item"_L1],
                                                 source["key"_L1]}).toJson(QJsonDocument::Compact));
}

Array observedItems(const Array &rows, const Object &current, const Object &last, const Array &prefix,
                    const Object &record)
{
    QHash<QString, Object> known;
    for (const auto &base : {current, last}) {
        if (base["local"_L1].toBool()) continue;
        for (const auto &v : base["items"_L1].toArray()) {
            const auto row = v.toObject();
            auto identity = occurrenceIdentity(row);
            if (!identity.isEmpty()) known.insert(identity, row);
        }
    }
    QSet<QString> keys;
    Array result;
    for (const auto &v : rows) {
        auto row = cleanItem(v.toObject());
        require(!row.isEmpty(), "Invalid observed playlist row");
        row.insert("source_extension"_L1, record["extension"_L1]);
        row.insert("source_account"_L1, record["account"_L1]);
        row.insert("source_generation"_L1, record["generation"_L1]);
        const auto key = row.value("occurrence_key"_L1).toString();
        require(key.isEmpty() || !keys.contains(key), "Repeated playlist occurrence key");
        keys.insert(key);
        // For unkeyed duplicates only the host-retained prefix is proof of
        // continuity. Two fresh reads at the same rank are independent.
        Object previous;
        if (result.size() < prefix.size()) {
            previous = prefix.at(result.size()).toObject();
            auto retained = previous;
            retained.remove("occurrence_id"_L1);
            retained.remove("artwork_receipt"_L1);
            if (!row.contains("added_at_ms"_L1)) retained.remove("added_at_ms"_L1);
            require(retained == row, "Changed playlist continuation prefix");
        } else if (!key.isEmpty()) {
            previous = known.value(occurrenceIdentity(row));
        }
        if (!row.contains("added_at_ms"_L1) && previous.contains("added_at_ms"_L1))
            row.insert("added_at_ms"_L1, previous["added_at_ms"_L1]);
        row.insert("occurrence_id"_L1, previous.isEmpty() ? mint("occurrence")
                                                         : previous["occurrence_id"_L1].toString());
        result.append(row);
    }
    return result;
}

Object archive(const AppPaths::Profile &profile, Object record, const Array &rows, QString *error, const QString &appendTo = {})
{
    return accessStore(profile.data, true, error, [&](const Db &db) {
        const auto service = record["service"_L1].toString();
        const auto account = record["account"_L1].toString();
        const auto key = record["key"_L1].toString();
        const auto extension = record["extension"_L1].toString();
        const auto generation = record["generation"_L1].toInteger();
        require(!service.isEmpty() && !account.isEmpty() && !key.isEmpty() && !extension.isEmpty()
                && generation > 0, "Missing playlist identity");
        const auto connection = record.value("connection_id"_L1).toString();
        if (!record.value("recovery"_L1).toBool()) {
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
        Object current, last, lastHistory;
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
            require(!current.isEmpty(), "Missing saved playlist revision");
            const auto latest = current["latest_observation"_L1].toString();
            last = latest == current["revision"_L1].toString() ? current : fetch(db, id, latest, &lastHistory);
        }
        Array prefix;
        if (!appendTo.isEmpty()) {
            const auto parent = last.value("revision"_L1) == appendTo ? last : fetch(db, id, appendTo);
            prefix = parent["items"_L1].toArray();
            require(!parent.isEmpty() && !parent["local"_L1].toBool() && !parent["recovery"_L1].toBool()
                    && parent["connection_id"_L1] == connection && parent["generation"_L1].toInteger() == generation
                    && prefix.size() <= rows.size(),
                    "Invalid playlist continuation");
        }
        auto items = observedItems(rows, current, last, prefix, record);
        ObservedArtwork::capture(profile, db, rows, items, prefix);
        record.insert("id"_L1, id);
        record.insert("local"_L1, false);
        record.insert("independent"_L1, false);
        // A shorter, uncounted terminal response cannot prove a deletion.
        if (!record["total_count"_L1].isDouble() && rows.size() < current.value("count"_L1).toInteger())
            record.insert("complete"_L1, false);
        const bool advance = current.isEmpty() || (!current["local"_L1].toBool()
            && !record.value("recovery"_L1).toBool() && !record.value("verified_readback"_L1).toBool()
            && (record["complete"_L1].toBool() || (!current["complete"_L1].toBool()
                && rows.size() >= current.value("count"_L1).toInteger())));
        // Retain explicit recovery points even when the upstream revision
        // matches the latest passive observation.
        const auto matches = [&](const Object &saved) {
            for (auto it = record.constBegin(); it != record.constEnd(); ++it) {
                // A partial result still anchors a connection-bound cursor.
                if (record.value("complete"_L1).toBool() && (it.key() == "connection_id"_L1 || it.key() == "generation"_L1))
                    continue;
                if (saved[it.key()] != it.value()) return false;
            }
            return !saved["recovery"_L1].toBool();
        };
        const auto sameItems = [&](const Object &saved, bool repeat) {
            const auto prior = saved.value("items"_L1).toArray();
            if (prior.size() != items.size()) return false;
            // An exact repeat of an entire result is a no-op. Never transfer
            // unkeyed IDs by rank into a changed result or another cursor chain.
            for (qsizetype i = 0; i < items.size(); ++i) {
                auto old = prior.at(i).toObject();
                auto row = items.at(i).toObject();
                if (old == row) continue;
                old.remove("source_generation"_L1);
                row.remove("source_generation"_L1);
                if (repeat && row.value("occurrence_key"_L1).toString().isEmpty()
                    && lastHistory.value("parent"_L1).toString() == appendTo) {
                    old.remove("occurrence_id"_L1);
                    row.remove("occurrence_id"_L1);
                }
                if (old != row) return false;
            }
            return true;
        };
        const bool sameBoundary = current.value("revision"_L1) == last.value("revision"_L1)
            || current.value("revision"_L1) == lastHistory.value("after"_L1);
        if (sameBoundary && !record.value("recovery"_L1).toBool() && !last.isEmpty()
            && matches(last) && sameItems(last, true)) return last;
        Array dated;
        for (qsizetype i = prefix.size(); i < rows.size(); ++i)
            if (rows.at(i).toObject()["added_at_ms"_L1].toInteger() > 0) dated.append(i);
        // A full confirmation following a short read updates the observation
        // pointer but cannot be an edit of an already identical saved order.
        const bool confirmed = advance && matches(current) && sameItems(current, false);
        return save(db, record, items, advance && !confirmed, true, current,
                    {{"parent"_L1, appendTo}, {"dated"_L1, dated}});
    });
}

Object metadata(const QString &extension, const QString &account, qint64 generation, const Object &root,
                const QString &kind, const QString &ordering, qint64 total, bool complete)
{
    const auto ref = root["source"_L1].toObject();
    auto title = root["title"_L1].toString();
    if (title.isEmpty()) title = root["name"_L1].toString();
    if (title.isEmpty()) title = ref["key"_L1].toString();
    return {{"extension"_L1, extension}, {"account"_L1, account}, {"generation"_L1, generation},
            {"service"_L1, ref["service"_L1].toString()}, {"key"_L1, ref["key"_L1].toString()}, {"title"_L1, title},
            {"collection_kind"_L1, kind}, {"ordering"_L1, ordering}, {"complete"_L1, complete},
            {"total_count"_L1, total < 0 ? QJsonValue::Null : QJsonValue(total)}, {"item"_L1, root}};
}
} // namespace

QJsonArray ObservedPlaylists::list(QString *error) const
{
    return accessStore(m_profile.data, false, error, [](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM playlists p JOIN versions v ON p.head=v.revision"
                         " ORDER BY p.service,p.account,v.seq DESC");
        Array result;
        while (q.next()) result.append(summary(q));
        return result;
    });
}

QJsonArray ObservedPlaylists::history(const QString &id, QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM versions v JOIN playlists p USING(id)"
                         " WHERE id=? ORDER BY v.seq DESC", id.toStdString());
        Array result;
        while (q.next()) result.append(summary(q));
        return result;
    });
}

QJsonObject ObservedPlaylists::read(const QString &id, const QString &revision, QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) { return fetch(db, id, revision); });
}

QJsonObject ObservedPlaylists::lookup(const QString &service, const QString &account, const QString &key,
                                      QString *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        return fetch(db, findId(db, service, account, key));
    });
}

QVector<ObservedPlaylists::ArtworkReceipt> ObservedPlaylists::readArtworkReceipts(
    const QJsonArray &items, QString *error) const
{
    bool anyToken = false;
    for (const auto &v : items) {
        if (!v.toObject().value("artwork_receipt"_L1).toString().isEmpty()) {
            anyToken = true;
            break;
        }
    }
    if (!anyToken) return {};
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        QVector<ArtworkReceipt> out(items.size());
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
        for (qsizetype i = 0; i < items.size(); ++i) {
            const auto row = items.at(i).toObject();
            const auto token = row.value("artwork_receipt"_L1).toString();
            if (token.isEmpty()) continue;
            if (!parsed.contains(token)) {
                sql::Query q(db, "SELECT passage FROM observed_artwork WHERE token=?", token.toStdString());
                Object saved;
                if (q.next()) {
                    const auto raw = QByteArray(q.text(0).data(), qsizetype(q.text(0).size()));
                    if (ObservedArtwork::digest(raw) == token) {
                        const auto doc = QJsonDocument::fromJson(raw);
                        if (doc.isObject()) saved = doc.object();
                    }
                }
                parsed.insert(token, saved);
            }
            const auto saved = parsed.value(token);
            if (saved.isEmpty() || saved.value("owner"_L1) != ObservedArtwork::coordinate(row)) continue;
            const auto state = saved.value("state"_L1).toString();
            if (state != "matched"_L1 && state != "pending"_L1) continue;
            ArtworkReceipt receipt;
            receipt.recordingId = saved.value("recording"_L1).toString();
            if (saved.contains("listing"_L1)) {
                try {
                    const auto listing = ObservedArtwork::unpack(saved.value("listing"_L1));
                    receipt.listingId = QString::fromUtf8(md::textMember(listing, "id"));
                } catch (const md::CodecError &) {
                }
            }
            const auto digest = saved.value("digest"_L1).toString().toLower();
            if (isValidSha256(digest)) receipt.sha256 = digest;
            out[i] = std::move(receipt);
        }
        return out;
    });
}

QJsonObject ObservedPlaylists::observe(const Object &result, QString *error, const QString &appendTo) const
{
    const auto root = cleanItem(result["item"_L1].toObject());
    if (result["kind"_L1] != "item"_L1 || root["kind"_L1] != "playlist"_L1
        || !result["items"_L1].isArray() || !result["has_more"_L1].isBool()) {
        if (error) *error = u"Expected a playlist detail"_s;
        return {};
    }
    const auto session = result["session"_L1].toObject();
    const auto items = result["items"_L1].toArray();
    const auto total = result["total_count"_L1].toInteger(-1);
    auto kind = result["collection_kind"_L1].toString();
    if (result["detail_dynamic"_L1].toBool()) kind = u"generated"_s;
    if (kind != "finite"_L1 && kind != "generated"_L1) kind = u"unknown"_s;
    const bool complete = kind == "finite"_L1 && !result["has_more"_L1].toBool()
        && result["next_cursor"_L1].toString().isEmpty() && (total < 0 || total == items.size());
    auto record = metadata(session["extension_id"_L1].toString(), result["account_pin"_L1].toString(),
                   session["connection_generation"_L1].toInteger(), root, kind, result["ordering"_L1].toString(),
                   total, complete);
    record.insert("connection_id"_L1, session["connection_id"_L1]);
    return archive(m_profile, record, items, error, appendTo);
}

QJsonObject ObservedPlaylists::commit(const QString &id, const QString &expectedRevision, const Array &items,
                                      QString *error, const QString &title) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto base = fetch(db, id);
        auto current = base;
        require(!expectedRevision.isEmpty() && current["revision"_L1].toString() == expectedRevision,
                "Playlist revision changed");
        auto rows = localItems(items, current["items"_L1].toArray());
        if (rows == current["items"_L1].toArray() && (title.isEmpty() || title == current["title"_L1]))
            return current;
        current.insert("local"_L1, true);
        current.remove("recovery"_L1);
        current.remove("provider_revision"_L1);
        current.insert("base_revision"_L1, expectedRevision);
        current.insert("total_count"_L1, current["complete"_L1].toBool() ? QJsonValue(items.size()) : QJsonValue::Null);
        if (!title.isEmpty()) {
            require(!title.trimmed().isEmpty(), "Playlist name required");
            current.insert("title"_L1, title);
            auto root = current["item"_L1].toObject();
            root.insert("title"_L1, title);
            current.insert("item"_L1, root);
        }
        return save(db, current, rows, true, false, base);
    });
}

QJsonObject ObservedPlaylists::fork(const QString &title, const Array &items, QString *error,
                                   bool captureArtwork) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        require(!title.trimmed().isEmpty(), "Playlist name required");
        const auto id = mint("playlist");
        const Object root{{"kind"_L1, "playlist"_L1}, {"title"_L1, title}, {"source"_L1, Object{}}};
        auto record = metadata({}, {}, 0, root, u"finite"_s, u"manual"_s, items.size(), true);
        record.insert("id"_L1, id);
        record.insert("local"_L1, true);
        record.insert("independent"_L1, true);
        record.insert("latest_observation"_L1, QString{});
        sql::write(db, "INSERT INTO playlists(id) VALUES(?)", id.toStdString());
        auto rows = localItems(items, {});
        if (captureArtwork) {
            ObservedArtwork::capture(m_profile, db, items, rows, {});
        }
        return save(db, record, rows, true, false);
    });
}

QJsonObject ObservedPlaylists::follow(const QString &id, const QString &head, const QString &observation,
                                      QString *error) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto current = fetch(db, id);
        require(!head.isEmpty() && !observation.isEmpty() && current["revision"_L1] == head
                && current["local"_L1].toBool() && !current["independent"_L1].toBool()
                && current["latest_observation"_L1] == observation, "Playlist changed. Review again.");
        auto latest = fetch(db, id, observation);
        require(latest["complete"_L1].toBool() && latest["collection_kind"_L1] == "finite"_L1
                && !latest["recovery"_L1].toBool() && !latest["local"_L1].toBool(),
                "Open the service playlist and finish loading it before following");
        for (auto key : {"account"_L1, "extension"_L1, "service"_L1, "key"_L1})
            require(latest[key] == current[key], "Playlist identity changed");
        latest.remove("verified_readback"_L1);
        return save(db, latest, latest["items"_L1].toArray(), true, true, current);
    });
}

QJsonObject ObservedPlaylists::preserveRemote(const QString &extension, const QString &account,
    qint64 generation, const QString &service, const ExtensionPlaylistDetail &detail, QString *error, const QString &verifiedConnection) const
{
    if (!detail.complete || detail.collectionKind != "finite"_L1 || detail.revision.isEmpty()
        || !detail.nextCursor.isEmpty() || (detail.totalCount >= 0 && detail.totalCount != detail.items.size())) {
        if (error) *error = u"Recovery requires a complete finite playlist and revision"_s;
        return {};
    }
    const auto reference = [&](QString type, const QString &key) {
        return Object{{"service"_L1, service}, {"item"_L1, type}, {"key"_L1, key}};
    };
    Object root{{"kind"_L1, "playlist"_L1}, {"title"_L1, detail.title},
                {"source"_L1, reference(u"playlist"_s, detail.playlistId)}};
    auto record = metadata(extension, account, generation, root, detail.collectionKind,
                           detail.ordering, detail.items.size(), true);
    record.insert("provider_revision"_L1, detail.revision);
    if (verifiedConnection.isEmpty()) record.insert("recovery"_L1, true);
    else {
        record.insert("verified_readback"_L1, true);
        record.insert("connection_id"_L1, verifiedConnection);
    }
    Array items;
    for (const auto &entry : detail.items) {
        const auto &track = entry.track;
        Object item{{"kind"_L1, "track"_L1}, {"source"_L1, reference(u"track"_s, entry.item)},
                    {"item"_L1, entry.item}, {"occurrence_key"_L1, entry.occurrenceKey},
                    {"title"_L1, track.title}, {"artist"_L1, track.artistName},
                    {"album"_L1, track.albumTitle}, {"duration_ms"_L1, track.durationMs},
                    {"playable"_L1, entry.item.isEmpty() ? "unplayable"_L1 : "unknown"_L1}};
        if (track.extensionListing && track.extensionListing->service == service
            && track.extensionListing->key == entry.item && track.isPublicExtensionListing()) {
            auto ref = item["source"_L1].toObject();
            ref.insert("scope"_L1, "public"_L1);
            item.insert("source"_L1, ref);
        }
        if (!track.extensionArtworkSha256.isEmpty() || track.extensionArtworkProvisional) {
            Object art{{"provisional"_L1, track.extensionArtworkProvisional}};
            if (!track.extensionArtworkSha256.isEmpty()) art.insert("sha256"_L1, track.extensionArtworkSha256);
            item.insert("artwork"_L1, art);
        }
        if (entry.addedAtMs) item.insert("added_at_ms"_L1, *entry.addedAtMs);
        items.append(item);
    }
    return archive(m_profile, record, items, error);
}

namespace {
md::Value textValue(const QJsonValue &value)
{
    return md::stringValue(value.toString().toStdString());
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
    for (auto field : {"service", "account", "key", "collection_kind", "ordering"}) {
        const auto value = record[QLatin1StringView(field)];
        if (!value.toString().isEmpty()) md::setMember(source, field, textValue(value));
    }
    md::setMember(source, "observed_at_ms", number(record["observed_at_ms"_L1].toInteger()));
    md::setMember(source, "complete", md::Value{record["complete"_L1].toBool()});
    const auto total = record["total_count"_L1].toInteger(-1);
    if (total >= 0) md::setMember(source, "total_count", number(total));
    return source;
}

md::Value portableOccurrence(const Object &row, qsizetype source, const ObservedArtwork::Passage &art)
{
    auto occurrence = md::object();
    md::setMember(occurrence, "id", textValue(row["occurrence_id"_L1]));
    const auto place = row["occurrence_id"_L1].toString();
    const auto recording = art.recordings.value(place);
    if (const auto listing = art.listings.value(place); !listing.isEmpty())
        md::setMember(occurrence, "bound_to", textValue(listing));
    md::setMember(occurrence, "recording", recording.isEmpty() ? md::Value{} : textValue(recording));
    md::setMember(occurrence, "status", md::stringValue(
        !recording.isEmpty() ? "resolved" : row["playable"_L1] == "unplayable"_L1 ? "missing" : "unresolved"));
    auto display = md::object();
    for (auto field : {"title", "artist", "album"}) {
        auto value = row[QLatin1StringView(field)];
        if (value.isString()) md::setMember(display, field, textValue(value));
    }
    const auto album = row["release"_L1].toObject().value("title"_L1);
    if (album.isString()) md::setMember(display, "album", textValue(album));
    const auto duration = row["duration_ms"_L1].toInteger();
    if (duration > 0) md::setMember(display, "duration_ms", number(duration));
    md::setMember(occurrence, "display", std::move(display));
    auto passage = md::object();
    if (source >= 0) md::setMember(passage, "source", number(source));
    const auto ref = row["source"_L1].toObject();
    for (auto field : {"service", "item", "key"}) {
        auto value = ref[QLatin1StringView(field)];
        if (value.isString()) md::setMember(passage, field, textValue(value));
    }
    for (auto field : {"occurrence_key", "playable"}) {
        auto value = row[QLatin1StringView(field)];
        if (value.isString()) md::setMember(passage, field, textValue(value));
    }
    const auto date = row["added_at_ms"_L1].toInteger();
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
    Object row;
    qsizetype source = -1;
    md::Value::Array episodes, dates;
};

struct Event {
    Object summary, evidence;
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
    full = !record["independent"_L1].toBool();
    binding = full && isValidServiceName(record["service"_L1].toString());
    // Historical exports stop at their own insertion. The live head can also
    // carry later observations that never displaced a pinned or complete order.
    sql::Query q(db, "SELECT summary,items FROM versions WHERE id=?1 AND"
                 " (?2=0 OR seq<=(SELECT seq FROM versions WHERE revision=?3)) ORDER BY seq",
                 record["id"_L1].toString().toStdString(), historical, record["revision"_L1].toString().toStdString());
    QString head;
    qsizetype revision = -1, version = 0;
    Order saved;
    while (q.next()) {
        const auto summary = parse(q.text(0));
        Object evidence;
        const auto rows = unpack(q.bytes(1), summary, &evidence);
        const auto cause = evidence.value("cause"_L1).toString();
        const bool advance = evidence.value("advanced"_L1).toBool();
        if (evidence.isEmpty() || evidence.value("after"_L1).toString() != head
            || (advance && cause.isEmpty())) return false;
        if (cause == "ordering"_L1) {
            const auto previous = evidence.value("previous"_L1).toString();
            if (!portableOrder(summary["ordering"_L1].toString())
                || (!previous.isEmpty() && !portableOrder(previous))) return false;
        }
        const bool observed = !summary["local"_L1].toBool();
        const auto order = identities(rows);
        events.append(Event{summary, evidence, order, observed ? version : -1, revision});
        const auto openers = evidence.value("openers"_L1).toObject();
        for (qsizetype i = 0; i < rows.size(); ++i) {
            auto &trace = traces[order.at(i)];
            if (trace.row.isEmpty() || advance) trace.row = rows.at(i).toObject();
            if (!observed) continue;
            if (trace.source < 0) trace.source = version;
            if (trace.episodes.empty() || md::member(trace.episodes.back(), "closed")) {
                const auto opener = openers[order.at(i)];
                if (!opener.isString()) return false;
                auto episode = md::object();
                md::setMember(episode, "id", textValue(opener));
                md::setMember(episode, "version", number(version));
                trace.episodes.push_back(std::move(episode));
            }
        }
        if (observed) {
            for (const auto &v : evidence.value("dated"_L1).toArray()) {
                const auto i = v.toInteger(-1);
                require(i >= 0 && i < rows.size(), "Damaged playlist date evidence");
                const auto date = rows.at(i).toObject()["added_at_ms"_L1].toInteger();
                auto &trace = traces.at(order.at(i));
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
        head = summary["revision"_L1].toString();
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
                agreed = summary["complete"_L1].toBool() ? head : QString{};
            }
        }
        saved = order;
    }
    if (head != record["revision"_L1].toString()) return false;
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
    for (qsizetype i = 0; i < places.size(); ++i) {
        const auto &trace = traces.at(places.at(i));
        add(i < record["count"_L1].toInteger() ? Occurrence : Former, portableOccurrence(trace.row, trace.source, art));
    }
    for (const auto &event : events) {
        if (event.version < 0) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(event.evidence["version"_L1]));
        md::setMember(body, "at", number(event.summary["observed_at_ms"_L1].toInteger()));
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
        if (!data["advanced"_L1].toBool()) continue;
        const auto cause = data["cause"_L1].toString();
        auto body = md::object();
        md::setMember(body, "id", textValue(event.summary["revision"_L1]));
        md::setMember(body, "at", number(event.summary["observed_at_ms"_L1].toInteger()));
        md::setMember(body, "order", encodeOrder(event.order, indexes, previous));
        md::setMember(body, "cause", textValue(data["cause"_L1]));
        if (cause == "apply"_L1 || cause == "first-source-version"_L1)
            md::setMember(body, "version", number(event.version));
        if (cause == "apply"_L1) md::setMember(body, "proposal", number(proposal++));
        if (cause == "reorder"_L1) md::setMember(body, "sort", md::stringValue("org.muzaiten.manual"));
        if (cause == "remove"_L1) md::setMember(body, "occurrence", number(indexes.value(data["removed"_L1].toString())));
        if (cause == "ordering"_L1) {
            md::setMember(body, "ordering", textValue(event.summary["ordering"_L1]));
            md::setMember(body, "previous", data["previous"_L1].toString().isEmpty()
                ? md::Value{} : textValue(data["previous"_L1]));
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
        if (!event.evidence.contains("proposal"_L1)) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(event.evidence["proposal"_L1]));
        md::setMember(body, "version", number(event.version));
        md::setMember(body, "base", number(event.boundary));
        md::Value::Array delta;
        for (const auto &v : event.evidence["changes"_L1].toArray()) {
            const auto change = v.toObject();
            auto item = md::object();
            md::setMember(item, "kind", textValue(change["kind"_L1]));
            md::setMember(item, "occurrence", number(indexes.value(change["id"_L1].toString())));
            if (change.contains("below"_L1))
                md::setMember(item, "below", number(indexes.value(change["below"_L1].toString())));
            md::setMember(item, "applied", number(event.boundary + 1));
            delta.push_back(std::move(item));
        }
        md::setMember(body, "changes", md::Value{std::move(delta)});
        add(Proposal, std::move(body));
    }
    if (binding) {
        auto body = md::object();
        for (auto field : {"service", "account", "key"})
            md::setMember(body, field, textValue(record[QLatin1StringView(field)]));
        if (!agreed.isEmpty()) md::setMember(body, "baseline_revision", textValue(agreed));
        add(Binding, std::move(body));
    }
}
} // namespace

QJsonObject ObservedPlaylists::exportMzt(const QString &id, const QString &revision, QString *error, bool sharing,
                                         bool includePersonal, const QString &file) const
{
    if (!file.isEmpty() && revision.isEmpty()) {
        if (error) *error = u"Choose a saved revision for file export."_s;
        return {};
    }
    History history;
    ObservedArtwork::Passage art;
    bool selected = false;
    const auto record = accessStore(m_profile.data, false, error, [&](const Db &db) {
        const auto target = fetch(db, id, revision);
        if (!target.isEmpty()) {
            selected = !sharing && history.load(db, target, !revision.isEmpty());
            art.select(db, m_profile, target["items"_L1].toArray(), sharing, includePersonal);
        }
        return target;
    });
    if (record.isEmpty()) return {};
    try {
        auto header = md::object();
        md::setMember(header, "format", md::stringValue("mzt"));
        md::setMember(header, "version", number(1));
        md::setMember(header, "draft", number(6));
        md::setMember(header, "profile", md::stringValue("private"));
        md::setMember(header, "kind", md::stringValue("playlist"));
        md::setMember(header, "playlist", textValue(record["id"_L1]));
        md::setMember(header, "revision", textValue(record["revision"_L1]));
        md::setMember(header, "name", textValue(record["title"_L1]));
        md::setMember(header, "updated_at", number(record["observed_at_ms"_L1].toInteger()));
        Array losses;
        md::Value::Array sources;
        if (selected) {
            md::setMember(header, "history", md::stringValue(history.full ? "full" : "orders"));
            for (const auto &event : std::as_const(history.events))
                if (event.version >= 0) sources.push_back(portableSource(event.summary));
            if (history.full && !history.binding) losses.append("binding-omitted"_L1);
        } else {
            losses.append("history-omitted"_L1);
            if (!record["local"_L1].toBool()) sources.push_back(portableSource(record));
        }
        if (!sources.empty()) md::setMember(header, "sources", md::Value{std::move(sources)});
        if (!record["complete"_L1].toBool()) md::setMember(header, "partial", selection("observed-segment"));
        const auto ordering = record["ordering"_L1].toString();
        if (portableOrder(ordering))
            md::setMember(header, "ordering", textValue(record["ordering"_L1]));
        else if (!ordering.isEmpty()) losses.append("ordering-omitted"_L1);
        for (auto field : {"unbound"_L1, "pending"_L1, "ambiguous"_L1, "excluded"_L1})
            if (art.counts[field].toInteger() > 0) losses.append("artwork-"_L1 + field);
        md::Value::Array names;
        for (const auto &name : std::as_const(losses)) names.push_back(textValue(name));
        md::setMember(header, "losses", md::Value{std::move(names)});
        std::stringstream buffer;
        md::DocumentWriter writer(buffer, md::Carrier::Mzt);
        md::TransformContext context({});
        md::TransformRecords records(&context.memory);
        for (const auto &[key, body] : art.records)
            records.emplace_back(key.first, body, &context.memory);
        if (!selected) {
            for (const auto &v : record["items"_L1].toArray()) {
                auto occurrence = portableOccurrence(v.toObject(), record["local"_L1].toBool() ? -1 : 0, art);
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
            return {};
        }
        Object out{{"mzt_base64"_L1, QString::fromLatin1(bytes.toBase64())},
                   {"losses"_L1, losses}, {"coverage"_L1, art.counts}};
        if (!file.isEmpty()) {
            if (!ObservedExport::publish(out, file)) {
                if (error) *error = u"Choose a new absolute .mzt path in an existing writable folder."_s;
                return {};
            }
            out.remove("mzt_base64"_L1);
            out.insert("written"_L1, true);
        }
        return out;
    } catch (const md::CodecError &e) {
        if (error) *error = QString::fromUtf8(e.what());
        return {};
    }
}
