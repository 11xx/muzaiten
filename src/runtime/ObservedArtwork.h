#pragma once

#include "core/JsonQt.h"
#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/SharingProjection.h"
#include "native/Crypto.h"

#include <algorithm>
#include <filesystem>
#include <map>

namespace ObservedArtwork {
namespace sql = muzaiten::domain::detail;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
namespace jsonqt = muzaiten::jsonqt;
using namespace Qt::StringLiterals;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
using Db = sql::Database;

// The archive owns its compact passage. The digest in an occurrence is
// only an index into this profile and never grants access to a provider.
inline QByteArray encoded(const Object &object)
{
    return jsonqt::toJsonBytes(object);
}

inline QString digest(const QByteArray &bytes)
{
    return QString::fromStdString(muzaiten::native::sha256Hex(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(bytes.constData()), static_cast<size_t>(bytes.size()))));
}

inline Object coordinate(const Object &row)
{
    Object result = Object::object();
    for (std::string_view field : {"source", "listing", "source_extension", "source_account", "kind"}) {
        if (const auto *v = jsonqt::findField(row, field)) {
            result[std::string(field)] = *v;
        }
    }
    return result;
}

inline bool safeKey(std::string_view spelling)
{
    const auto token = QString::fromUtf8(spelling).trimmed();
    if (token.isEmpty() || token.startsWith(u"//") || token.contains(u"://") || token.contains(QChar::Null))
        return false;
    const qsizetype colon = token.indexOf(QLatin1Char(':'));
    if (colon > 0) {
        bool validScheme = token.at(0).isLetter();
        for (qsizetype i = 1; validScheme && i < colon; ++i) {
            const QChar c = token.at(i);
            validScheme = c.isLetterOrNumber() || c == QLatin1Char('+') || c == QLatin1Char('-') || c == QLatin1Char('.');
        }
        if (validScheme) {
            const QString scheme = token.left(colon).toLower();
            if (scheme == u"http" || scheme == u"https" || scheme == u"file" || scheme == u"data"
                || scheme == u"blob" || scheme == u"ftp")
                return false;
        }
    }
    return true;
}

inline QString pack(md::ByteView bytes)
{
    return QString::fromLatin1(QByteArrayView(reinterpret_cast<const char *>(bytes.data()),
                                              qsizetype(bytes.size())).toByteArray().toBase64());
}

inline md::Value unpack(const muzaiten::native::Json &value)
{
    auto raw = QByteArray::fromBase64(jsonqt::qstrVal(value).toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
    return md::decodeRecord({reinterpret_cast<const std::uint8_t *>(raw.constData()), size_t(raw.size())});
}

// Keep the generation lease and schema verification of a normal Core reader.
// All joins below run in one read transaction on that installation.
struct Snapshot {
    domain::CoreStore guard;
    Db db;
    explicit Snapshot(const domain::CorePath &path)
        : guard(sql::checkedResult(domain::CoreStore::open(path))),
          db(std::filesystem::path(path.filePath().toStdString()), false,
             sql::privateFileExists(std::filesystem::path(path.filePath().toStdString())
                                    .parent_path() / "history.sqlite"))
    {
        db.exec("BEGIN");
        sql::Query meta(db, "SELECT local_generation,writer_origin FROM core_meta WHERE singleton=1");
        if (!meta.next() || meta.text(0) != path.generationId().text()
            || meta.text(1) != sql::checkedResult(guard.installation()).writerOrigin
            || sql::pragma(db, "PRAGMA application_id") != sql::applicationId
            || sql::pragma(db, "PRAGMA user_version") != sql::schemaVersion)
            sql::fail(domain::CoreErrorCode::Rejected, "Unexpected artwork database");
    }

    static std::unique_ptr<Snapshot> open(const AppPaths::Profile &profile)
    {
        const auto selected = domain::HistoryPath::readSelectedGeneration(profile);
        if (!selected) return {};
        const auto path = domain::CorePath::checked(profile, selected->generation);
        if (!path) return {};
        auto result = sql::storeResult([&] { return std::make_unique<Snapshot>(*path); });
        return result ? std::move(*result) : nullptr;
    }

    bool privateDerived(std::string_view id) const
    {
        sql::Query q(db, R"(SELECT 1 FROM identity i JOIN link l ON l.private_rid=i.rid
            WHERE i.public_id=? AND l.private_derived=1 AND l.private_rid IS NOT NULL LIMIT 1)", id);
        return q.next();
    }

    Object capture(const Object &owner, const QString &expected) const
    {
        const auto source = jsonqt::fieldObject(owner, "source");
        const auto *listingPtr = muzaiten::native::getObject(owner, "listing");
        const auto listing = listingPtr != nullptr ? *listingPtr : source;
        const auto extension = jsonqt::qstr(owner, "source_extension").toStdString();
        const auto account = jsonqt::qstr(owner, "source_account").toStdString();
        const auto scope = jsonqt::qstr(listing, "scope");
        const bool pub = scope == "public"_L1;
        const Object ambiguous = {{"state", "ambiguous"}};
        const Object excluded = {{"state", "excluded"}};
        if (extension.empty() || account.empty() || !safeKey(jsonqt::qstr(source, "key").toStdString())
            || !safeKey(jsonqt::qstr(listing, "key").toStdString()) || jsonqt::qstr(listing, "item").isEmpty()
            || (!scope.isEmpty() && !pub && scope != "account"_L1 && scope != "unspecified"_L1)
            || (pub && jsonqt::qstr(source, "scope") != "public"_L1)) return excluded;
        const auto identity = [&](const Object &ref, std::string_view kind, bool isPublic) {
            sql::Query q(db, R"(SELECT public_id FROM ops_observation_identity
                WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4
                  AND item=?5 AND opaque_key=?6 AND record_kind=?7)",
                isPublic ? 0 : 1, isPublic ? "" : extension, isPublic ? "" : account,
                jsonqt::qstr(ref, "service").toStdString(), jsonqt::qstr(ref, "item").toStdString(),
                jsonqt::qstr(ref, "key").toStdString(), kind);
            return q.next() ? std::string(q.text(0)) : std::string{};
        };
        const auto id = identity(listing, "listing", pub);
        if (id.empty()) return Object::object();
        if (!pub) {
            const auto pin = sql::readListingObservationOwner(db, id);
            if (!pin || pin->extension != extension || pin->account != account) return ambiguous;
        }
        sql::Query binding(db, R"(SELECT r.body,t.public_id FROM identity i JOIN record r ON r.rid=i.rid
            JOIN link_key k ON k.from_rid=i.rid AND k.relation='listing-of' AND k.state=3
            JOIN identity t ON t.rid=k.to_rid JOIN record target ON target.rid=t.rid
            WHERE i.public_id=? AND r.kind='listing' LIMIT 2)", id);
        if (!binding.next()) return Object::object();
        const auto rec = std::string(binding.text(1));
        auto held = md::decodeRecord(binding.bytes(0));
        if (binding.next() || !rec.starts_with("recording_")) return ambiguous;
        const auto subject = identity(source, "recording", jsonqt::qstr(source, "scope") == "public"_L1);
        if ((!subject.empty() && subject != rec) || (subject.empty() && source != listing
            && (jsonqt::fieldValue(source, "key") != jsonqt::fieldValue(listing, "key")
                || jsonqt::fieldValue(source, "item") != jsonqt::fieldValue(listing, "item")
                || jsonqt::fieldValue(source, "service") != jsonqt::fieldValue(listing, "service"))))
            return ambiguous;
        if (md::textMember(held, "scope") != (pub ? "public" : "account")
            || md::textMember(held, "key") != jsonqt::qstr(listing, "key").toStdString()
            || md::textMember(held, "service") != jsonqt::qstr(listing, "service").toStdString())
            return excluded;
        for (auto key : {"extensions", "quality", "form"}) md::eraseMember(held, key);
        Object result = {
            {"state", "pending"},
            {"recording", rec},
            {"listing", jsonqt::jstr(pack(md::encodeRecord(held)))},
            {"digest", jsonqt::jstr(expected)},
            {"derived", privateDerived(rec)},
        };
        sql::Query rows(db, R"(SELECT a.public_id,l.body,e.body
            FROM identity i JOIN record recording ON recording.rid=i.rid AND recording.kind='recording'
            JOIN link_key k ON k.from_rid=i.rid AND k.relation='depicted-by' AND k.state=3
            JOIN link_head h ON h.k=k.k JOIN record l ON l.rid=h.rid
            JOIN identity a ON a.rid=k.to_rid JOIN record art ON art.rid=a.rid AND art.kind='artwork'
            JOIN ops_artwork_index x ON x.artwork_rid=a.rid JOIN record e ON e.rid=x.evidence_rid
            WHERE i.public_id=? ORDER BY a.public_id,h.rid,x.evidence_rid LIMIT 129)", rec);
        Array observations = Array::array();
        QString artwork, link, sha;
        int count = 0;
        bool denied = false, measured = false;
        while (rows.next()) {
            if (++count > 128) return ambiguous;
            if (rows.bytes(1).size() > 4096 || rows.bytes(2).size() > 8192) { denied = true; continue; }
            const auto relation = md::decodeRecord(rows.bytes(1));
            if (md::textMember(relation, "state") != "accepted" || md::member(relation, "extensions")
                || md::privateDerived(relation)) continue;
            const auto evidence = md::decodeRecord(rows.bytes(2));
            const auto *attr = md::member(evidence, "attribution");
            if (md::text(md::member(attr, "ref")) != id || md::textMember(evidence, "subject") != rows.text(0))
                continue;
            const auto *value = md::member(evidence, "value");
            const auto *bytes = md::get<md::Bytes>(md::member(value, "sha256"));
            if (!bytes || bytes->size() != 32) continue;
            auto hex = QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(bytes->data()), 32).toHex());
            if (!expected.isEmpty() && expected != hex) continue;
            const bool catalogue = md::textMember(evidence, "kind") == "catalogue-image/1";
            const auto *image = catalogue ? value : md::member(md::member(value, "source"), "account");
            const auto key = md::text(md::member(image, "key"));
            if (!image || !safeKey(key) || !safeKey(md::text(md::member(image, "service")))
                || md::member(evidence, "extensions")
                || md::member(attr, "label") || md::member(attr, "key")
                || (catalogue && (!pub || md::text(md::member(attr, "scope")) != "public"))
                || (!catalogue && (pub || md::textMember(evidence, "kind") != "private-image/1"))) {
                denied = true;
                continue;
            }
            const auto art = QString::fromUtf8(rows.text(0));
            if (!artwork.isEmpty() && (artwork != art || sha != hex)) return ambiguous;
            if (link.isEmpty()) link = pack(rows.bytes(1));
            artwork = art;
            sha = hex;
            const auto *sigs = md::member(value, "signatures");
            measured |= md::member(sigs, "placeholder/1") && md::member(sigs, "palette/1");
            const std::string raw = jsonqt::jstr(pack(rows.bytes(2)));
            if (std::ranges::find(observations, muzaiten::native::Json(raw)) == observations.end())
                observations.push_back(raw);
        }
        if (!artwork.isEmpty()) {
            result["artwork"] = jsonqt::jstr(artwork);
            result["digest"] = jsonqt::jstr(sha);
            result["evidence"] = std::move(observations);
            result["link"] = jsonqt::jstr(link);
            result["state"] = "matched";
            result["measured"] = measured;
        } else if (denied) result["state"] = "excluded";
        return result;
    }
};

// Each opaque receipt commits to both the saved owner and the evidence.
// A copied or reordered row can retain it, a changed coordinate cannot.
inline void capture(const AppPaths::Profile &profile, const Db &archive, const Array &raw,
                    Array &items, const Array &prefix)
{
    const auto snapshot = Snapshot::open(profile);
    QHash<QByteArray, QString> receipts;
    bool ready = false;
    const auto isLowerHex64 = [](const QString &s) {
        if (s.size() != 64) return false;
        for (const QChar c : s) {
            const ushort u = c.unicode();
            if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
        }
        return true;
    };
    const size_t prefixSize = prefix.is_array() ? prefix.size() : 0;
    for (size_t i = 0; i < items.size(); ++i) {
        auto &row = items[i];
        if (!row.is_object()) continue;
        if (i < prefixSize) {
            if (const auto *receipt = jsonqt::findField(prefix[i], "artwork_receipt")) {
                row["artwork_receipt"] = *receipt;
            } else {
                row.erase("artwork_receipt");
            }
            continue;
        }
        const auto &input = raw.is_array() && i < raw.size() ? raw[i] : Object::object();
        const auto image = jsonqt::fieldObject(input, "artwork");
        const auto expected = jsonqt::qstr(image, "sha256").toLower();
        const bool excluded = jsonqt::boolField(input, "exclude_artwork", false)
            || jsonqt::boolField(image, "provisional", false)
            || (image.contains("sha256") && !isLowerHex64(expected));
        if (!snapshot && !excluded) continue;
        const auto rowKind = jsonqt::qstr(row, "kind");
        if (rowKind != "track"_L1 && rowKind != "recording"_L1) continue;
        const auto owner = coordinate(row);
        const auto key = jsonqt::toJsonBytes(Array::array({owner, jsonqt::jstr(expected), excluded}));
        if (!receipts.contains(key)) {
            auto passage = excluded ? Object{{"state", "excluded"}} : snapshot->capture(owner, expected);
            QString token;
            if (!passage.empty()) {
                passage["owner"] = owner;
                auto bytes = encoded(passage);
                token = digest(bytes);
                if (!ready) {
                    archive.exec("CREATE TABLE IF NOT EXISTS observed_artwork(token TEXT PRIMARY KEY,passage TEXT NOT NULL)");
                    ready = true;
                }
                sql::write(archive, "INSERT OR IGNORE INTO observed_artwork VALUES(?,?)",
                           token.toStdString(), bytes.toStdString());
            }
            receipts.insert(key, token);
        }
        if (!receipts[key].isEmpty()) {
            row["artwork_receipt"] = jsonqt::jstr(receipts[key]);
        }
    }
}

struct Passage {
    using Key = std::pair<md::RecordKind, std::string>;
    std::map<Key, md::Bytes> records;
    QHash<QString, QString> recordings, listings;
    Object counts = {{"matched", 0}, {"unbound", 0}, {"ambiguous", 0}, {"pending", 0},
                     {"excluded", 0}, {"placeholder", 0}, {"palette", 0}, {"pdq", 0}};
    void count(std::string_view field)
    {
        counts[std::string(field)] = jsonqt::int64Field(counts, field, 0) + 1;
    }

    void add(md::RecordKind kind, md::Value body)
    {
        auto key = Key{kind, std::string(md::textMember(body, "id"))};
        if (!records.contains(key)) records.emplace(std::move(key), md::encodeNamed(kind, body));
    }

    void entity(md::RecordKind kind, const QString &id)
    {
        auto body = md::object();
        md::setMember(body, "id", md::stringValue(id.toStdString()));
        add(kind, std::move(body));
    }

    void select(const Db &archive, const AppPaths::Profile &profile, const Array &items, bool sharing, bool includePersonal)
    {
        using enum md::RecordKind;
        QHash<QString, Object> cache;
        const auto snapshot = Snapshot::open(profile);
        if (!items.is_array()) return;
        for (const auto &row : items) {
            if (!row.is_object()) { count("unbound"); continue; }
            const auto token = jsonqt::qstr(row, "artwork_receipt");
            if (token.isEmpty()) { count("unbound"); continue; }
            if (!cache.contains(token)) {
                sql::Query q(archive, "SELECT passage FROM observed_artwork WHERE token=?", token.toStdString());
                if (!q.next()) sql::fail(domain::CoreErrorCode::Rejected, "Missing saved artwork");
                const auto raw = QByteArray(q.text(0).data(), qsizetype(q.text(0).size()));
                if (digest(raw) != token) sql::fail(domain::CoreErrorCode::Rejected, "Damaged saved artwork");
                auto parsedSaved = jsonqt::parseJsonObject(raw);
                auto saved = parsedSaved ? std::move(*parsedSaved) : Object::object();
                const auto sha = jsonqt::qstr(saved, "digest");
                // The descriptor pins the original before a signer finishes.
                // An unpinned miss cannot acquire a later edition's image.
                if (snapshot && !jsonqt::boolField(saved, "measured", false) && !sha.isEmpty()
                    && jsonqt::qstr(saved, "state") != "excluded"_L1) {
                    const auto held = snapshot->capture(jsonqt::fieldObject(saved, "owner"), sha);
                    if (jsonqt::qstr(held, "state") == "matched"_L1
                        && jsonqt::fieldValue(held, "recording") == jsonqt::fieldValue(saved, "recording")
                        && jsonqt::fieldValue(held, "listing") == jsonqt::fieldValue(saved, "listing")
                        && (!saved.contains("artwork")
                            || (jsonqt::fieldValue(held, "artwork") == jsonqt::fieldValue(saved, "artwork")
                                && jsonqt::fieldValue(held, "link") == jsonqt::fieldValue(saved, "link")))) {
                        saved["artwork"] = jsonqt::fieldValue(held, "artwork");
                        saved["evidence"] = jsonqt::fieldValue(held, "evidence");
                        saved["link"] = jsonqt::fieldValue(held, "link");
                        saved["state"] = "matched";
                    }
                }
                cache.insert(token, std::move(saved));
            }
            const auto saved = cache.value(token);
            if (jsonqt::fieldValue(saved, "owner") != coordinate(row)
                || jsonqt::qstr(saved, "state") == "excluded"_L1) {
                count("excluded");
                continue;
            }
            if (jsonqt::qstr(saved, "state") == "ambiguous"_L1) { count("ambiguous"); continue; }
            const auto rec = jsonqt::qstr(saved, "recording");
            if (sharing && (jsonqt::boolField(saved, "derived", false)
                            || (snapshot && snapshot->privateDerived(rec.toStdString()))))
                throw md::CodecError("PRIV-SHARING-PRIVATE-DERIVED");
            entity(Recording, rec);
            recordings.insert(jsonqt::qstr(row, "occurrence_id"), rec);
            if (jsonqt::qstr(saved, "state") == "pending"_L1) { count("pending"); continue; }
            bool admitted = false, placeholder = false, palette = false, pdq = false;
            for (const auto &image : jsonqt::fieldArray(saved, "evidence")) {
                auto evidence = unpack(image);
                if (sharing && (!includePersonal || md::textMember(evidence, "kind") != "catalogue-image/1"
                    || md::textMember(evidence, "class") == "private")) continue;
                const auto *sigs = md::member(md::member(evidence, "value"), "signatures");
                placeholder |= md::member(sigs, "placeholder/1") != nullptr;
                palette |= md::member(sigs, "palette/1") != nullptr;
                pdq |= md::member(sigs, "pdq/2") != nullptr;
                add(Evidence, std::move(evidence));
                admitted = true;
            }
            if (!admitted) { count("excluded"); continue; }
            auto listing = unpack(jsonqt::fieldValue(saved, "listing"));
            listings.insert(jsonqt::qstr(row, "occurrence_id"), QString::fromUtf8(md::textMember(listing, "id")));
            add(Listing, std::move(listing));
            entity(Artwork, jsonqt::qstr(saved, "artwork"));
            add(Link, unpack(jsonqt::fieldValue(saved, "link")));
            count("matched");
            if (placeholder) count("placeholder");
            if (palette) count("palette");
            if (pdq) count("pdq");
            if (!placeholder || !palette) count("pending");
        }
    }
};
} // namespace ObservedArtwork
