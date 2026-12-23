#include "runtime/ObservedPlaylists.h"

#include "domain/CoreSql.h"
#include "extensions/ExtensionTypes.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "runtime/ObservedArtwork.h"
#include "runtime/ObservedExport.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace {
namespace sql = muzaiten::domain::detail;
namespace md = muzaiten::musicdata;
using Db = sql::Database;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;

void require(bool valid, const char *message)
{
    if (!valid) sql::fail(muzaiten::domain::CoreErrorCode::Rejected, message);
}

std::string mint(std::string_view kind)
{
    return md::TypeId::mint(kind).format();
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
auto accessStore(const std::string &data, bool write, std::string *error, F call,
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
        if (error) *error = result.error().detail;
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
    const auto uncompressed = muzaiten::native::zlibUncompressPrefixed(
        std::span<const std::uint8_t>(raw.data(), raw.size()));
    require(uncompressed.has_value(), "Damaged playlist contents");
    const auto parsed = muzaiten::native::parseJson(
        std::string_view(reinterpret_cast<const char *>(uncompressed->data()), uncompressed->size()));
    require(parsed.has_value(), "Damaged playlist contents");
    const Object *rows = nullptr;
    if (parsed->is_array()) {
        rows = &(*parsed);
    } else if (parsed->is_object()) {
        rows = muzaiten::native::findField(*parsed, "items");
    }
    require(rows && rows->is_array()
            && static_cast<std::int64_t>(rows->size()) == muzaiten::native::getInt64(record, "count", -1),
            "Damaged playlist contents");
    if (history) *history = parsed->is_object() ? muzaiten::native::getObjectOrEmpty(*parsed, "history") : Object::object();
    return *rows;
}

Object fetch(const Db &db, const std::string &id, const std::string &revision = {}, Object *history = nullptr)
{
    sql::Query q(db, "SELECT v.summary,p.latest,v.items FROM playlists p JOIN versions v ON v.id=p.id"
                     " AND v.revision=coalesce(nullif(?2,''),p.head) WHERE p.id=?1",
                 id, revision);
    if (!q.next()) return Object::object();
    auto record = summary(q);
    record["items"] = unpack(q.bytes(2), record, history);
    return record;
}

std::string findId(const Db &db, const std::string &service, const std::string &account, const std::string &key)
{
    sql::Query q(db, "SELECT id FROM playlists WHERE service=? AND account=? AND key=?",
                 service, account, key);
    return q.next() ? std::string(q.text(0)) : std::string{};
}

using Order = std::vector<std::string>;

Order identities(const Array &items)
{
    Order result;
    if (!items.is_array()) return result;
    result.reserve(items.size());
    for (const auto &v : items) result.push_back(muzaiten::native::getString(v, "occurrence_id"));
    return result;
}

// An accepted upstream replacement applies exactly the differences against
// the saved order. Absence requires a complete reading. Compare relative order
// among survivors so insertions and removals alone never imply moves.
Array changes(const Order &base, const Order &next, bool complete)
{
    const std::unordered_set<std::string> before(base.begin(), base.end()), after(next.begin(), next.end());
    Array result = Array::array();
    Order survivors;
    for (const auto &id : base) {
        if (after.contains(id)) survivors.push_back(id);
        else if (!complete) return Array::array();
        else result.push_back(Object{{"kind", "absence"}, {"id", id}});
    }
    std::unordered_set<std::string> placed;
    std::size_t rank = 0;
    std::string previous;
    for (const auto &id : next) {
        while (rank < survivors.size() && placed.contains(survivors.at(rank))) ++rank;
        const bool added = !before.contains(id);
        const bool moved = !added && survivors.at(rank) != id;
        placed.insert(id);
        if (added || moved) {
            Object change = {{"kind", added ? "addition" : "move"}, {"id", id}};
            if (!previous.empty()) change["below"] = previous;
            result.push_back(std::move(change));
        }
        previous = id;
    }
    return result;
}

Object save(const Db &db, Object record, const Array &items, bool advance, bool upstream,
            const Object &current = Object::object(), Object history = Object::object())
{
    const auto before = identities(muzaiten::native::getArrayOrEmpty(current, "items"));
    const auto after = identities(items);
    history["advanced"] = advance;
    history["after"] = muzaiten::native::getString(current, "revision");
    if (upstream) {
        history["version"] = mint("version");
        Object openers = Object::object();
        const std::unordered_set<std::string> saved(before.begin(), before.end());
        for (const auto &place : after)
            if (!saved.contains(place)) openers[place] = mint("episode");
        history["openers"] = std::move(openers);
    }
    if (current.empty()) {
        history["cause"] = upstream ? "first-source-version" : "snapshot";
    } else if (advance && upstream) {
        const auto delta = changes(before, after, muzaiten::native::getBool(record, "complete", false));
        if (!delta.empty() && muzaiten::native::getValue(current, "ordering") == muzaiten::native::getValue(record, "ordering")) {
            history["cause"] = "apply";
            history["proposal"] = mint("proposal");
            history["changes"] = delta;
        } else if (before == after && muzaiten::native::getValue(current, "ordering") != muzaiten::native::getValue(record, "ordering")) {
            history["cause"] = "ordering";
            history["previous"] = muzaiten::native::getValue(current, "ordering");
        }
    } else if (advance && before != after) {
        const std::unordered_set<std::string> retained(after.begin(), after.end());
        auto remaining = before;
        std::erase_if(remaining, [&](const std::string &entry) { return !retained.contains(entry); });
        if (remaining == after && before.size() == after.size() + 1) {
            history["cause"] = "remove";
            for (const auto &entry : before)
                if (!retained.contains(entry)) history["removed"] = entry;
        } else if (before.size() == after.size() && remaining.size() == before.size()) {
            history["cause"] = "reorder";
        }
    }
    const std::string id = muzaiten::native::getString(record, "id");
    const std::string revision = mint("revision");
    record.erase("items");
    record["revision"] = revision;
    record["count"] = static_cast<std::int64_t>(items.size());
    record["observed_at_ms"] = static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    if (upstream) record["latest_observation"] = revision;
    const Object payload = {{"items", items}, {"history", std::move(history)}};
    const auto compressed = muzaiten::native::zlibCompressPrefixed(muzaiten::native::dumpJson(payload), 1);
    require(!compressed.empty(), "Unable to encode playlist");
    sql::write(db, "INSERT INTO versions(id,revision,summary,items) VALUES(?,?,?,?)",
               id, revision, json(record),
               md::ByteView(compressed.data(), compressed.size()));
    sql::write(db, "UPDATE playlists SET head=CASE WHEN ? THEN ? ELSE head END,"
                   " latest=CASE WHEN ? THEN ? ELSE latest END WHERE id=?",
               advance, revision, upstream, revision, id);
    record["items"] = items;
    return record;
}

Object strings(const Object &source, std::initializer_list<std::string_view> keys)
{
    Object result = Object::object();
    for (auto key : keys) {
        if (const Object *v = muzaiten::native::findField(source, key); v && v->is_string()) {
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
        const auto ref = strings(muzaiten::native::getObjectOrEmpty(source, name), {"service", "item", "key",
                                                                     "scope", "playable", "form"});
        if (!ref.empty()) item[std::string(name)] = ref;
    }
    auto release = strings(muzaiten::native::getObjectOrEmpty(source, "release"), {"title"});
    if (release.empty()) {
        if (const Object *albumVal = muzaiten::native::findField(source, "album"); albumVal && albumVal->is_string()) {
            release["title"] = *albumVal;
        }
    }
    if (!release.empty()) item["release"] = std::move(release);
    for (std::string_view key : {"duration_ms", "added_at_ms", "track_number", "disc_number"}) {
        if (muzaiten::native::getInt64(source, key, 0) > 0) item[std::string(key)] = muzaiten::native::getValue(source, key);
    }
    if (const Object *playableVal = muzaiten::native::findField(source, "playable"); playableVal && playableVal->is_boolean())
        item["playable"] = playableVal->get<bool>() ? "playable" : "unplayable";
    if (const Object *explicitVal = muzaiten::native::findField(source, "explicit"); explicitVal && explicitVal->is_boolean())
        item["explicit"] = *explicitVal;
    return item;
}

Array localItems(const Array &items, const Array &base)
{
    std::unordered_set<std::string> known, used;
    if (base.is_array()) {
        for (const auto &v : base) known.insert(muzaiten::native::getString(v, "occurrence_id"));
    }
    Array result = Array::array();
    if (!items.is_array()) return result;
    for (const auto &input : items) {
        auto row = cleanItem(input);
        // Independent copies retain each source account for fresh admission.
        for (std::string_view name : {"source_extension", "source_account", "source_generation", "queue_source", "artwork_receipt"}) {
            if (const Object *v = muzaiten::native::findField(input, name)) row[std::string(name)] = *v;
        }
        require(!row.empty(), "Invalid local playlist row");
        auto id = muzaiten::native::getString(input, "occurrence_id");
        if (!known.contains(id) || used.contains(id)) id = mint("occurrence");
        used.insert(id);
        row["occurrence_id"] = id;
        result.push_back(std::move(row));
    }
    return result;
}

std::string occurrenceIdentity(const Object &row)
{
    const auto key = muzaiten::native::getString(row, "occurrence_key");
    if (key.empty()) return {};
    const auto source = muzaiten::native::getObjectOrEmpty(row, "source");
    return muzaiten::native::dumpJson(Array::array({
        key,
        muzaiten::native::getValue(source, "service"),
        muzaiten::native::getValue(source, "item"),
        muzaiten::native::getValue(source, "key"),
    }));
}

Array observedItems(const Array &rows, const Object &current, const Object &last, const Array &prefix,
                    const Object &record)
{
    std::unordered_map<std::string, Object> known;
    for (const auto &base : {current, last}) {
        if (muzaiten::native::getBool(base, "local", false)) continue;
        for (const auto &row : muzaiten::native::getArrayOrEmpty(base, "items")) {
            auto identity = occurrenceIdentity(row);
            if (!identity.empty()) known.insert_or_assign(identity, row);
        }
    }
    std::unordered_set<std::string> keys;
    Array result = Array::array();
    const std::size_t prefixSize = prefix.is_array() ? prefix.size() : 0;
    for (const auto &v : rows) {
        auto row = cleanItem(v);
        require(!row.empty(), "Invalid observed playlist row");
        row["source_extension"] = muzaiten::native::getValue(record, "extension");
        row["source_account"] = muzaiten::native::getValue(record, "account");
        row["source_generation"] = muzaiten::native::getValue(record, "generation");
        const auto key = muzaiten::native::getString(row, "occurrence_key");
        require(key.empty() || !keys.contains(key), "Repeated playlist occurrence key");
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
        } else if (!key.empty()) {
            if (const auto it = known.find(occurrenceIdentity(row)); it != known.end())
                previous = it->second;
        }
        if (!row.contains("added_at_ms") && previous.contains("added_at_ms"))
            row["added_at_ms"] = previous["added_at_ms"];
        row["occurrence_id"] = previous.empty() ? mint("occurrence")
                                                : muzaiten::native::getString(previous, "occurrence_id");
        result.push_back(std::move(row));
    }
    return result;
}

Object archive(const AppPaths::Profile &profile, Object record, const Array &rows, std::string *error, const std::string &appendTo = {})
{
    return accessStore(profile.data, true, error, [&](const Db &db) {
        const auto service = muzaiten::native::getString(record, "service");
        const auto account = muzaiten::native::getString(record, "account");
        const auto key = muzaiten::native::getString(record, "key");
        const auto extension = muzaiten::native::getString(record, "extension");
        const auto generation = muzaiten::native::getInt64(record, "generation", 0);
        require(!service.empty() && !account.empty() && !key.empty() && !extension.empty()
                && generation > 0, "Missing playlist identity");
        const auto connection = muzaiten::native::getString(record, "connection_id");
        if (!muzaiten::native::getBool(record, "recovery", false)) {
            // Generations increase within a connection. Returning to an account
            // can mint a new connection at generation one.
            require(!connection.empty(), "Missing playlist connection");
            db.exec("CREATE TABLE IF NOT EXISTS observed_connections("
                    " extension TEXT,connection TEXT,account TEXT,generation INTEGER,PRIMARY KEY(extension,connection))");
            sql::write(db, "INSERT INTO observed_connections VALUES(?,?,?,?) ON CONFLICT(extension,connection)"
                       " DO UPDATE SET generation=excluded.generation WHERE account=excluded.account"
                       " AND generation<=excluded.generation",
                       extension, connection, account, generation);
            require(sqlite3_changes(db.get()) == 1, "Stale playlist connection");
        }
        auto id = findId(db, service, account, key);
        Object current = Object::object(), last = Object::object(), lastHistory = Object::object();
        if (id.empty()) {
            id = mint("playlist");
            sql::write(db, "INSERT INTO playlists(id,service,account,key,extension,generation) VALUES(?,?,?,?,?,?)",
                       id, service, account, key, extension, generation);
        } else {
            sql::write(db, "UPDATE playlists SET generation=? WHERE id=? AND extension=?",
                       generation, id, extension);
            require(sqlite3_changes(db.get()) == 1, "Conflicting playlist provider");
            current = fetch(db, id, {}, &lastHistory);
            require(!current.empty(), "Missing saved playlist revision");
            const auto latest = muzaiten::native::getString(current, "latest_observation");
            last = latest == muzaiten::native::getString(current, "revision") ? current : fetch(db, id, latest, &lastHistory);
        }
        Array prefix = Array::array();
        if (!appendTo.empty()) {
            const auto parent = muzaiten::native::getString(last, "revision") == appendTo ? last : fetch(db, id, appendTo);
            prefix = muzaiten::native::getArrayOrEmpty(parent, "items");
            require(!parent.empty() && !muzaiten::native::getBool(parent, "local", false)
                    && !muzaiten::native::getBool(parent, "recovery", false)
                    && muzaiten::native::getString(parent, "connection_id") == connection
                    && muzaiten::native::getInt64(parent, "generation", 0) == generation
                    && prefix.size() <= rows.size(),
                    "Invalid playlist continuation");
        }
        auto items = observedItems(rows, current, last, prefix, record);
        ObservedArtwork::capture(profile, db, rows, items, prefix);
        record["id"] = id;
        record["local"] = false;
        record["independent"] = false;
        // A shorter, uncounted terminal response cannot prove a deletion.
        const Object *totalPtr = muzaiten::native::findField(record, "total_count");
        if ((!totalPtr || !totalPtr->is_number()) && static_cast<std::int64_t>(rows.size()) < muzaiten::native::getInt64(current, "count", 0))
            record["complete"] = false;
        const bool advance = current.empty() || (!muzaiten::native::getBool(current, "local", false)
            && !muzaiten::native::getBool(record, "recovery", false) && !muzaiten::native::getBool(record, "verified_readback", false)
            && (muzaiten::native::getBool(record, "complete", false) || (!muzaiten::native::getBool(current, "complete", false)
                && static_cast<std::int64_t>(rows.size()) >= muzaiten::native::getInt64(current, "count", 0))));
        // Retain explicit recovery points even when the upstream revision
        // matches the latest passive observation.
        const auto matches = [&](const Object &saved) {
            for (auto it = record.begin(); it != record.end(); ++it) {
                // A partial result still anchors a connection-bound cursor.
                if (muzaiten::native::getBool(record, "complete", false)
                    && (it.key() == "connection_id" || it.key() == "generation"))
                    continue;
                if (muzaiten::native::getValue(saved, it.key()) != it.value()) return false;
            }
            return !muzaiten::native::getBool(saved, "recovery", false);
        };
        const auto sameItems = [&](const Object &saved, bool repeat) {
            const auto prior = muzaiten::native::getArrayOrEmpty(saved, "items");
            if (prior.size() != items.size()) return false;
            // An exact repeat of an entire result is a no-op. Never transfer
            // unkeyed IDs by rank into a changed result or another cursor chain.
            for (std::size_t i = 0; i < items.size(); ++i) {
                auto old = prior[i];
                auto row = items[i];
                if (old == row) continue;
                old.erase("source_generation");
                row.erase("source_generation");
                if (repeat && muzaiten::native::getString(row, "occurrence_key").empty()
                    && muzaiten::native::getString(lastHistory, "parent") == appendTo) {
                    old.erase("occurrence_id");
                    row.erase("occurrence_id");
                }
                if (old != row) return false;
            }
            return true;
        };
        const bool sameBoundary = muzaiten::native::getValue(current, "revision") == muzaiten::native::getValue(last, "revision")
            || muzaiten::native::getValue(current, "revision") == muzaiten::native::getValue(lastHistory, "after");
        if (sameBoundary && !muzaiten::native::getBool(record, "recovery", false) && !last.empty()
            && matches(last) && sameItems(last, true)) return last;
        Array dated = Array::array();
        for (std::size_t i = prefix.size(); i < rows.size(); ++i)
            if (muzaiten::native::getInt64(rows[i], "added_at_ms", 0) > 0) dated.push_back(static_cast<std::int64_t>(i));
        // A full confirmation following a short read updates the observation
        // pointer but cannot be an edit of an already identical saved order.
        const bool confirmed = advance && matches(current) && sameItems(current, false);
        return save(db, record, items, advance && !confirmed, true, current,
                    Object{{"parent", appendTo}, {"dated", std::move(dated)}});
    }, Object::object());
}

Object metadata(const std::string &extension, const std::string &account, std::int64_t generation, const Object &root,
                const std::string &kind, const std::string &ordering, std::int64_t total, bool complete)
{
    const auto ref = muzaiten::native::getObjectOrEmpty(root, "source");
    auto title = muzaiten::native::getString(root, "title");
    if (title.empty()) title = muzaiten::native::getString(root, "name");
    if (title.empty()) title = muzaiten::native::getString(ref, "key");
    Object res = {
        {"extension", extension},
        {"account", account},
        {"generation", generation},
        {"service", muzaiten::native::getString(ref, "service")},
        {"key", muzaiten::native::getString(ref, "key")},
        {"title", title},
        {"collection_kind", kind},
        {"ordering", ordering},
        {"complete", complete},
        {"total_count", total < 0 ? Object(nullptr) : Object(total)},
        {"item", root},
    };
    return res;
}
} // namespace

Array ObservedPlaylists::list(std::string *error) const
{
    return accessStore(m_profile.data, false, error, [](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM playlists p JOIN versions v ON p.head=v.revision"
                         " ORDER BY p.service,p.account,v.seq DESC");
        Array result = Array::array();
        while (q.next()) result.push_back(summary(q));
        return result;
    }, Array::array());
}

Array ObservedPlaylists::history(const std::string &id, std::string *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        sql::Query q(db, "SELECT v.summary,p.latest FROM versions v JOIN playlists p USING(id)"
                         " WHERE id=? ORDER BY v.seq DESC", id);
        Array result = Array::array();
        while (q.next()) result.push_back(summary(q));
        return result;
    }, Array::array());
}

Object ObservedPlaylists::read(const std::string &id, const std::string &revision, std::string *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) { return fetch(db, id, revision); }, Object::object());
}

Object ObservedPlaylists::lookup(const std::string &service, const std::string &account, const std::string &key,
                                 std::string *error) const
{
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        return fetch(db, findId(db, service, account, key));
    }, Object::object());
}

std::vector<ObservedPlaylists::ArtworkReceipt> ObservedPlaylists::readArtworkReceipts(
    const Array &items, std::string *error) const
{
    if (!items.is_array()) return {};
    bool anyToken = false;
    for (const auto &v : items) {
        if (!muzaiten::native::getString(v, "artwork_receipt").empty()) {
            anyToken = true;
            break;
        }
    }
    if (!anyToken) return {};
    return accessStore(m_profile.data, false, error, [&](const Db &db) {
        std::vector<ArtworkReceipt> out(items.size());
        if (sql::pragma(db, "SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='observed_artwork'") == 0) {
            return out;
        }
        const auto isValidSha256 = [](const std::string &value) {
            if (value.size() != 64) return false;
            for (const unsigned char u : value) {
                if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
            }
            return true;
        };
        std::unordered_map<std::string, Object> parsed;
        for (std::size_t i = 0; i < items.size(); ++i) {
            const auto &row = items[i];
            const auto token = muzaiten::native::getString(row, "artwork_receipt");
            if (token.empty()) continue;
            if (!parsed.contains(token)) {
                sql::Query q(db, "SELECT passage FROM observed_artwork WHERE token=?", token);
                Object saved = Object::object();
                if (q.next()) {
                    const std::string_view raw = q.text(0);
                    if (ObservedArtwork::digest(raw) == token) {
                        if (auto doc = muzaiten::native::parseJsonObject(raw)) saved = std::move(*doc);
                    }
                }
                parsed.insert_or_assign(token, std::move(saved));
            }
            const auto it = parsed.find(token);
            const Object &saved = it != parsed.end() ? it->second : Object::object();
            if (saved.empty() || muzaiten::native::getValue(saved, "owner") != ObservedArtwork::coordinate(row)) continue;
            const auto state = muzaiten::native::getString(saved, "state");
            if (state != "matched" && state != "pending") continue;
            ArtworkReceipt receipt;
            receipt.recordingId = muzaiten::native::getString(saved, "recording");
            if (saved.contains("listing")) {
                try {
                    const auto listing = ObservedArtwork::unpack(saved["listing"]);
                    receipt.listingId = std::string(md::textMember(listing, "id"));
                } catch (const md::CodecError &) {
                }
            }
            const auto digest = muzaiten::native::toLowerAscii(muzaiten::native::getString(saved, "digest"));
            if (isValidSha256(digest)) receipt.sha256 = digest;
            out[i] = std::move(receipt);
        }
        return out;
    });
}

Object ObservedPlaylists::observe(const Object &result, std::string *error, const std::string &appendTo) const
{
    const auto root = cleanItem(muzaiten::native::getObjectOrEmpty(result, "item"));
    const Object *itemsPtr = muzaiten::native::findField(result, "items");
    const Object *hasMorePtr = muzaiten::native::findField(result, "has_more");
    if (muzaiten::native::getString(result, "kind") != "item" || muzaiten::native::getString(root, "kind") != "playlist"
        || !itemsPtr || !itemsPtr->is_array() || !hasMorePtr || !hasMorePtr->is_boolean()) {
        if (error) *error = "Expected a playlist detail";
        return Object::object();
    }
    const auto session = muzaiten::native::getObjectOrEmpty(result, "session");
    const auto &items = *itemsPtr;
    const auto total = muzaiten::native::getInt64(result, "total_count", -1);
    auto kind = muzaiten::native::getString(result, "collection_kind");
    if (muzaiten::native::getBool(result, "detail_dynamic", false)) kind = "generated";
    if (kind != "finite" && kind != "generated") kind = "unknown";
    const bool complete = kind == "finite" && !hasMorePtr->get<bool>()
        && muzaiten::native::getString(result, "next_cursor").empty()
        && (total < 0 || total == static_cast<std::int64_t>(items.size()));
    auto record = metadata(muzaiten::native::getString(session, "extension_id"), muzaiten::native::getString(result, "account_pin"),
                   muzaiten::native::getInt64(session, "connection_generation", 0), root, kind, muzaiten::native::getString(result, "ordering"),
                   total, complete);
    record["connection_id"] = muzaiten::native::getValue(session, "connection_id");
    return archive(m_profile, record, items, error, appendTo);
}

Object ObservedPlaylists::commit(const std::string &id, const std::string &expectedRevision, const Array &items,
                                 std::string *error, const std::string &title) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto base = fetch(db, id);
        auto current = base;
        require(!expectedRevision.empty() && muzaiten::native::getString(current, "revision") == expectedRevision,
                "Playlist revision changed");
        auto rows = localItems(items, muzaiten::native::getArrayOrEmpty(current, "items"));
        if (rows == muzaiten::native::getArrayOrEmpty(current, "items")
            && (title.empty() || title == muzaiten::native::getString(current, "title")))
            return current;
        current["local"] = true;
        current.erase("recovery");
        current.erase("provider_revision");
        current["base_revision"] = expectedRevision;
        current["total_count"] = muzaiten::native::getBool(current, "complete", false)
            ? Object(static_cast<std::int64_t>(items.size())) : Object(nullptr);
        if (!title.empty()) {
            require(!muzaiten::native::trimUnicode(title).empty(), "Playlist name required");
            current["title"] = title;
            auto root = muzaiten::native::getObjectOrEmpty(current, "item");
            root["title"] = title;
            current["item"] = std::move(root);
        }
        return save(db, current, rows, true, false, base);
    }, Object::object());
}

Object ObservedPlaylists::fork(const std::string &title, const Array &items, std::string *error,
                               bool captureArtwork) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        require(!muzaiten::native::trimUnicode(title).empty(), "Playlist name required");
        const auto id = mint("playlist");
        const Object root = {{"kind", "playlist"}, {"title", title}, {"source", Object::object()}};
        auto record = metadata({}, {}, 0, root, "finite", "manual",
                               static_cast<std::int64_t>(items.is_array() ? items.size() : 0), true);
        record["id"] = id;
        record["local"] = true;
        record["independent"] = true;
        record["latest_observation"] = "";
        sql::write(db, "INSERT INTO playlists(id) VALUES(?)", id);
        auto rows = localItems(items, Array::array());
        if (captureArtwork) {
            ObservedArtwork::capture(m_profile, db, items, rows, Array::array());
        }
        return save(db, record, rows, true, false);
    }, Object::object());
}

Object ObservedPlaylists::follow(const std::string &id, const std::string &head, const std::string &observation,
                                 std::string *error) const
{
    return accessStore(m_profile.data, true, error, [&](const Db &db) {
        const auto current = fetch(db, id);
        require(!head.empty() && !observation.empty() && muzaiten::native::getString(current, "revision") == head
                && muzaiten::native::getBool(current, "local", false) && !muzaiten::native::getBool(current, "independent", false)
                && muzaiten::native::getString(current, "latest_observation") == observation, "Playlist changed. Review again.");
        auto latest = fetch(db, id, observation);
        require(muzaiten::native::getBool(latest, "complete", false) && muzaiten::native::getString(latest, "collection_kind") == "finite"
                && !muzaiten::native::getBool(latest, "recovery", false) && !muzaiten::native::getBool(latest, "local", false),
                "Open the service playlist and finish loading it before following");
        for (std::string_view key : {"account", "extension", "service", "key"})
            require(muzaiten::native::getValue(latest, key) == muzaiten::native::getValue(current, key), "Playlist identity changed");
        latest.erase("verified_readback");
        return save(db, latest, muzaiten::native::getArrayOrEmpty(latest, "items"), true, true, current);
    }, Object::object());
}

Object ObservedPlaylists::preserveRemote(const std::string &extension, const std::string &account,
    std::int64_t generation, const std::string &service, const ExtensionPlaylistDetail &detail, std::string *error, const std::string &verifiedConnection) const
{
    if (!detail.complete || detail.collectionKind != "finite" || detail.revision.empty()
        || !detail.nextCursor.empty() || (detail.totalCount >= 0 && static_cast<std::size_t>(detail.totalCount) != detail.items.size())) {
        if (error) *error = "Recovery requires a complete finite playlist and revision";
        return Object::object();
    }
    const auto reference = [&](std::string_view type, const std::string &key) {
        return Object{{"service", service}, {"item", std::string(type)}, {"key", key}};
    };
    Object root = {{"kind", "playlist"}, {"title", detail.title},
                   {"source", reference("playlist", detail.playlistId)}};
    auto record = metadata(extension, account, generation, root, detail.collectionKind,
                           detail.ordering, static_cast<std::int64_t>(detail.items.size()), true);
    record["provider_revision"] = detail.revision;
    if (verifiedConnection.empty()) record["recovery"] = true;
    else {
        record["verified_readback"] = true;
        record["connection_id"] = verifiedConnection;
    }
    Array items = Array::array();
    for (const auto &entry : detail.items) {
        const auto &track = entry.track;
        Object item = {
            {"kind", "track"},
            {"source", reference("track", entry.item)},
            {"item", entry.item},
            {"occurrence_key", entry.occurrenceKey},
            {"title", track.title},
            {"artist", track.artistName},
            {"album", track.albumTitle},
            {"duration_ms", track.durationMs},
            {"playable", entry.item.empty() ? "unplayable" : "unknown"},
        };
        if (track.extensionListing && track.extensionListing->service == service
            && track.extensionListing->key == entry.item && track.isPublicExtensionListing()) {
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

md::Value textValue(const std::string &value)
{
    return md::stringValue(value);
}

md::Value number(std::int64_t value)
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
        if (const auto *value = muzaiten::native::findField(record, field);
            value && value->is_string() && !value->get_ref<const std::string &>().empty()) {
            md::setMember(source, field, textValue(*value));
        }
    }
    md::setMember(source, "observed_at_ms", number(muzaiten::native::getInt64(record, "observed_at_ms", 0)));
    md::setMember(source, "complete", md::Value{muzaiten::native::getBool(record, "complete", false)});
    const auto total = muzaiten::native::getInt64(record, "total_count", -1);
    if (total >= 0) md::setMember(source, "total_count", number(total));
    return source;
}

md::Value portableOccurrence(const Object &row, std::int64_t source, const ObservedArtwork::Passage &art)
{
    auto occurrence = md::object();
    const auto place = muzaiten::native::getString(row, "occurrence_id");
    md::setMember(occurrence, "id", textValue(place));
    const auto recIt = art.recordings.find(place);
    const std::string recording = recIt != art.recordings.end() ? recIt->second : std::string{};
    if (const auto lstIt = art.listings.find(place); lstIt != art.listings.end() && !lstIt->second.empty())
        md::setMember(occurrence, "bound_to", textValue(lstIt->second));
    md::setMember(occurrence, "recording", recording.empty() ? md::Value{} : textValue(recording));
    md::setMember(occurrence, "status", md::stringValue(
        !recording.empty() ? "resolved" : muzaiten::native::getString(row, "playable") == "unplayable" ? "missing" : "unresolved"));
    auto display = md::object();
    for (std::string_view field : {"title", "artist", "album"}) {
        if (const auto *value = muzaiten::native::findField(row, field); value && value->is_string()) {
            md::setMember(display, field, textValue(*value));
        }
    }
    const auto releaseObj = muzaiten::native::getObjectOrEmpty(row, "release");
    if (const auto *album = muzaiten::native::findField(releaseObj, "title"); album && album->is_string()) {
        md::setMember(display, "album", textValue(*album));
    }
    const auto duration = muzaiten::native::getInt64(row, "duration_ms", 0);
    if (duration > 0) md::setMember(display, "duration_ms", number(duration));
    md::setMember(occurrence, "display", std::move(display));
    auto passage = md::object();
    if (source >= 0) md::setMember(passage, "source", number(source));
    const auto ref = muzaiten::native::getObjectOrEmpty(row, "source");
    for (std::string_view field : {"service", "item", "key"}) {
        if (const auto *value = muzaiten::native::findField(ref, field); value && value->is_string()) {
            md::setMember(passage, field, textValue(*value));
        }
    }
    for (std::string_view field : {"occurrence_key", "playable"}) {
        if (const auto *value = muzaiten::native::findField(row, field); value && value->is_string()) {
            md::setMember(passage, field, textValue(*value));
        }
    }
    const auto date = muzaiten::native::getInt64(row, "added_at_ms", 0);
    if (date > 0) md::setMember(passage, "added_at_ms", number(date));
    md::setMember(occurrence, "source", std::move(passage));
    return occurrence;
}

bool portableOrder(const std::string &order)
{
    if (order == "manual" || order == "newest-first" || order == "oldest-first" || order == "top-voted") {
        return true;
    }
    const auto segments = muzaiten::native::split(order, '.', true);
    if (segments.size() < 2) return false;
    for (const auto seg : segments) {
        if (seg.empty()) return false;
        const auto first = static_cast<unsigned char>(seg[0]);
        if (first < 'a' || first > 'z') return false;
        for (std::size_t i = 1; i < seg.size(); ++i) {
            const auto u = static_cast<unsigned char>(seg[i]);
            if (!((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '-')) return false;
        }
    }
    return true;
}

bool isValidServiceName(const std::string &value)
{
    if (value.empty()) return false;
    bool needAlnum = true;
    for (const unsigned char u : value) {
        const bool isAlnum = (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9');
        if (isAlnum) {
            needAlnum = false;
        } else if ((u == '.' || u == '-') && !needAlnum) {
            needAlnum = true;
        } else {
            return false;
        }
    }
    return !needAlnum;
}

using Ranks = std::unordered_map<std::string, std::int64_t>;

Ranks ranks(const Order &order)
{
    Ranks result;
    for (std::size_t i = 0; i < order.size(); ++i)
        result.insert_or_assign(order.at(i), static_cast<std::int64_t>(i));
    return result;
}

std::int64_t rankValue(const Ranks &map, const std::string &key, std::int64_t fallback = 0)
{
    if (const auto it = map.find(key); it != map.end()) return it->second;
    return fallback;
}

// Places refer to the exported document. A run, in contrast, addresses
// consecutive ranks in the immediately preceding saved order.
md::Value encodeOrder(const Order &order, const Ranks &places, const Order &previous = {})
{
    const auto prior = ranks(previous);
    md::Value::Array result;
    for (std::size_t i = 0; i < order.size();) {
        const auto start = rankValue(prior, order.at(i), -1);
        if (start < 0) {
            result.push_back(number(rankValue(places, order.at(i++))));
            continue;
        }
        std::size_t length = 1;
        while (i + length < order.size()
               && static_cast<std::size_t>(start) + length < previous.size()
               && order.at(i + length) == previous.at(static_cast<std::size_t>(start) + length))
            ++length;
        md::Value::Array run;
        run.push_back(number(start));
        run.push_back(number(static_cast<std::int64_t>(length)));
        result.push_back(md::Value{std::move(run)});
        i += length;
    }
    return md::Value{std::move(result)};
}

struct Trace {
    Object row = Object::object();
    std::int64_t source = -1;
    md::Value::Array episodes, dates;
};

struct Event {
    Object summary = Object::object();
    Object evidence = Object::object();
    Order order;
    std::int64_t version = -1, boundary = -1;
};

struct History {
    std::vector<Event> events;
    std::map<std::string, Trace> traces;
    Order places, baseline;
    std::string agreed;
    bool full = false;
    bool binding = false;

    bool load(const Db &db, const Object &record, bool historical);
    void write(md::DocumentWriter &writer, const Object &record, const ObservedArtwork::Passage &art);
};

bool History::load(const Db &db, const Object &record, bool historical)
{
    full = !muzaiten::native::getBool(record, "independent", false);
    binding = full && isValidServiceName(muzaiten::native::getString(record, "service"));
    // Historical exports stop at their own insertion. The live head can also
    // carry later observations that never displaced a pinned or complete order.
    sql::Query q(db, "SELECT summary,items FROM versions WHERE id=?1 AND"
                 " (?2=0 OR seq<=(SELECT seq FROM versions WHERE revision=?3)) ORDER BY seq",
                 muzaiten::native::getString(record, "id"), historical, muzaiten::native::getString(record, "revision"));
    std::string head;
    std::int64_t revision = -1, version = 0;
    Order saved;
    while (q.next()) {
        const auto summary = parse(q.text(0));
        Object evidence = Object::object();
        const auto rows = unpack(q.bytes(1), summary, &evidence);
        const auto cause = muzaiten::native::getString(evidence, "cause");
        const bool advance = muzaiten::native::getBool(evidence, "advanced", false);
        if (evidence.empty() || muzaiten::native::getString(evidence, "after") != head
            || (advance && cause.empty())) return false;
        if (cause == "ordering") {
            const auto previous = muzaiten::native::getString(evidence, "previous");
            if (!portableOrder(muzaiten::native::getString(summary, "ordering"))
                || (!previous.empty() && !portableOrder(previous))) return false;
        }
        const bool observed = !muzaiten::native::getBool(summary, "local", false);
        const auto order = identities(rows);
        events.push_back(Event{summary, evidence, order, observed ? version : -1, revision});
        const auto openers = muzaiten::native::getObjectOrEmpty(evidence, "openers");
        for (std::size_t i = 0; i < rows.size(); ++i) {
            auto &trace = traces[order.at(i)];
            if (trace.row.empty() || advance) trace.row = rows[i];
            if (!observed) continue;
            if (trace.source < 0) trace.source = version;
            if (trace.episodes.empty() || md::member(trace.episodes.back(), "closed")) {
                const Object *opener = muzaiten::native::findField(openers, order.at(i));
                if (!opener || !opener->is_string()) return false;
                auto episode = md::object();
                md::setMember(episode, "id", textValue(*opener));
                md::setMember(episode, "version", number(version));
                trace.episodes.push_back(std::move(episode));
            }
        }
        if (observed) {
            for (const auto &v : muzaiten::native::getArrayOrEmpty(evidence, "dated")) {
                const auto i = muzaiten::native::getInt64(v).value_or(-1);
                require(i >= 0 && static_cast<std::size_t>(i) < rows.size(), "Damaged playlist date evidence");
                const auto date = muzaiten::native::getInt64(rows[static_cast<std::size_t>(i)], "added_at_ms", 0);
                auto &trace = traces.at(order.at(static_cast<std::size_t>(i)));
                auto entry = md::object();
                md::setMember(entry, "episode", number(static_cast<std::int64_t>(trace.episodes.size()) - 1));
                md::setMember(entry, "version", number(version));
                md::setMember(entry, "position", number(i + 1));
                md::setMember(entry, "text", md::stringValue(std::to_string(date)));
                md::setMember(entry, "utc", number(date));
                trace.dates.push_back(std::move(entry));
            }
            ++version;
        }
        if (!advance) continue;
        head = muzaiten::native::getString(summary, "revision");
        ++revision;
        if (full) {
            const std::unordered_set<std::string> current(order.begin(), order.end());
            for (const auto &place : std::as_const(saved)) {
                if (current.contains(place)) continue;
                auto &episodes = traces.at(place).episodes;
                if (episodes.empty()) return false;
                md::setMember(episodes.back(), "closed", number(revision));
            }
            if (observed) {
                baseline = order;
                agreed = muzaiten::native::getBool(summary, "complete", false) ? head : std::string{};
            }
        }
        saved = order;
    }
    if (head != muzaiten::native::getString(record, "revision")) return false;
    places = saved;
    const std::unordered_set<std::string> current(saved.begin(), saved.end());
    for (const auto &[id, trace] : traces)
        if (!current.contains(id)) places.push_back(id);
    return true;
}

void History::write(md::DocumentWriter &writer, const Object &record, const ObservedArtwork::Passage &art)
{
    using enum md::RecordKind;
    const auto add = [&](md::RecordKind kind, md::Value value) { writer.add(kind, md::encodeNamed(kind, value)); };
    const auto indexes = ranks(places);
    const auto recordCount = muzaiten::native::getInt64(record, "count", 0);
    for (std::size_t i = 0; i < places.size(); ++i) {
        const auto &trace = traces.at(places.at(i));
        add(static_cast<std::int64_t>(i) < recordCount ? Occurrence : Former, portableOccurrence(trace.row, trace.source, art));
    }
    for (const auto &event : events) {
        if (event.version < 0) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(muzaiten::native::getValue(event.evidence, "version")));
        md::setMember(body, "at", number(muzaiten::native::getInt64(event.summary, "observed_at_ms", 0)));
        md::setMember(body, "observed", encodeOrder(event.order, indexes));
        if (event.boundary >= 0) md::setMember(body, "after_revision", number(event.boundary));
        md::Value::Array sources;
        sources.push_back(number(event.version));
        md::setMember(body, "sources", md::Value{std::move(sources)});
        add(Version, std::move(body));
    }
    Order previous;
    std::int64_t proposal = 0;
    for (const auto &event : events) {
        const auto &data = event.evidence;
        if (!muzaiten::native::getBool(data, "advanced", false)) continue;
        const auto cause = muzaiten::native::getString(data, "cause");
        auto body = md::object();
        md::setMember(body, "id", textValue(muzaiten::native::getValue(event.summary, "revision")));
        md::setMember(body, "at", number(muzaiten::native::getInt64(event.summary, "observed_at_ms", 0)));
        md::setMember(body, "order", encodeOrder(event.order, indexes, previous));
        md::setMember(body, "cause", textValue(cause));
        if (cause == "apply" || cause == "first-source-version")
            md::setMember(body, "version", number(event.version));
        if (cause == "apply") md::setMember(body, "proposal", number(proposal++));
        if (cause == "reorder") md::setMember(body, "sort", md::stringValue("org.muzaiten.manual"));
        if (cause == "remove") md::setMember(body, "occurrence", number(rankValue(indexes, muzaiten::native::getString(data, "removed"))));
        if (cause == "ordering") {
            md::setMember(body, "ordering", textValue(muzaiten::native::getValue(event.summary, "ordering")));
            const auto prevOrder = muzaiten::native::getString(data, "previous");
            md::setMember(body, "previous", prevOrder.empty() ? md::Value{} : textValue(prevOrder));
        }
        add(Revision, std::move(body));
        previous = event.order;
    }
    if (!full) return;
    for (std::size_t i = 0; i < places.size(); ++i) {
        auto &trace = traces.at(places.at(i));
        auto body = md::object();
        md::setMember(body, "occurrence", number(static_cast<std::int64_t>(i)));
        md::setMember(body, "episodes", md::Value{std::move(trace.episodes)});
        if (!trace.dates.empty()) md::setMember(body, "added_at", md::Value{std::move(trace.dates)});
        add(Trace, std::move(body));
    }
    auto base = md::object();
    md::setMember(base, "order", encodeOrder(baseline, indexes));
    add(Baseline, std::move(base));
    for (const auto &event : events) {
        if (!event.evidence.contains("proposal")) continue;
        auto body = md::object();
        md::setMember(body, "id", textValue(muzaiten::native::getValue(event.evidence, "proposal")));
        md::setMember(body, "version", number(event.version));
        md::setMember(body, "base", number(event.boundary));
        md::Value::Array delta;
        for (const auto &change : muzaiten::native::getArrayOrEmpty(event.evidence, "changes")) {
            auto item = md::object();
            md::setMember(item, "kind", textValue(muzaiten::native::getValue(change, "kind")));
            md::setMember(item, "occurrence", number(rankValue(indexes, muzaiten::native::getString(change, "id"))));
            if (change.contains("below"))
                md::setMember(item, "below", number(rankValue(indexes, muzaiten::native::getString(change, "below"))));
            md::setMember(item, "applied", number(event.boundary + 1));
            delta.push_back(std::move(item));
        }
        md::setMember(body, "changes", md::Value{std::move(delta)});
        add(Proposal, std::move(body));
    }
    if (binding) {
        auto body = md::object();
        for (std::string_view field : {"service", "account", "key"})
            md::setMember(body, field, textValue(muzaiten::native::getValue(record, field)));
        if (!agreed.empty()) md::setMember(body, "baseline_revision", textValue(agreed));
        add(Binding, std::move(body));
    }
}
} // namespace

Object ObservedPlaylists::exportMzt(const std::string &id, const std::string &revision, std::string *error, bool sharing,
                                    bool includePersonal, const std::string &file) const
{
    if (!file.empty() && revision.empty()) {
        if (error) *error = "Choose a saved revision for file export.";
        return Object::object();
    }
    History history;
    ObservedArtwork::Passage art;
    bool selected = false;
    const auto record = accessStore(m_profile.data, false, error, [&](const Db &db) {
        const auto target = fetch(db, id, revision);
        if (!target.empty()) {
            selected = !sharing && history.load(db, target, !revision.empty());
            art.select(db, m_profile, muzaiten::native::getArrayOrEmpty(target, "items"), sharing, includePersonal);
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
        md::setMember(header, "playlist", textValue(muzaiten::native::getValue(record, "id")));
        md::setMember(header, "revision", textValue(muzaiten::native::getValue(record, "revision")));
        md::setMember(header, "name", textValue(muzaiten::native::getValue(record, "title")));
        md::setMember(header, "updated_at", number(muzaiten::native::getInt64(record, "observed_at_ms", 0)));
        Array losses = Array::array();
        md::Value::Array sources;
        if (selected) {
            md::setMember(header, "history", md::stringValue(history.full ? "full" : "orders"));
            for (const auto &event : std::as_const(history.events))
                if (event.version >= 0) sources.push_back(portableSource(event.summary));
            if (history.full && !history.binding) losses.push_back("binding-omitted");
        } else {
            losses.push_back("history-omitted");
            if (!muzaiten::native::getBool(record, "local", false)) sources.push_back(portableSource(record));
        }
        if (!sources.empty()) md::setMember(header, "sources", md::Value{std::move(sources)});
        if (!muzaiten::native::getBool(record, "complete", false)) md::setMember(header, "partial", selection("observed-segment"));
        const auto ordering = muzaiten::native::getString(record, "ordering");
        if (portableOrder(ordering))
            md::setMember(header, "ordering", textValue(ordering));
        else if (!ordering.empty()) losses.push_back("ordering-omitted");
        for (std::string_view field : {"unbound", "pending", "ambiguous", "excluded"})
            if (muzaiten::native::getInt64(art.counts, field, 0) > 0)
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
            const bool isLocal = muzaiten::native::getBool(record, "local", false);
            for (const auto &v : muzaiten::native::getArrayOrEmpty(record, "items")) {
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
        const std::string bytes = buffer.str();
        // Leave room for the IPC envelope and out-of-order replies.
        if (file.empty() && bytes.size() > 768 * 1024) {
            if (error) *error = "Choose a saved revision and a new .mzt file for this large playlist.";
            return Object::object();
        }
        Object out = {
            {"mzt_base64", muzaiten::native::toBase64(bytes)},
            {"losses", std::move(losses)},
            {"coverage", art.counts},
        };
        if (!file.empty()) {
            if (!ObservedExport::publish(out, file)) {
                if (error) *error = "Choose a new absolute .mzt path in an existing writable folder.";
                return Object::object();
            }
            out.erase("mzt_base64");
            out["written"] = true;
        }
        return out;
    } catch (const md::CodecError &e) {
        if (error) *error = e.what();
        return Object::object();
    }
}
