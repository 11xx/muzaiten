#pragma once

#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/SharingProjection.h"
#include "native/Crypto.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <filesystem>
#include <map>

namespace ObservedArtwork {
namespace sql = muzaiten::domain::detail;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
using namespace Qt::StringLiterals;
using Object = QJsonObject;
using Array = QJsonArray;
using Db = sql::Database;

// The archive owns its compact passage. The digest in an occurrence is
// only an index into this profile and never grants access to a provider.
inline QByteArray encoded(const Object &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

inline QString digest(const QByteArray &bytes)
{
    return QString::fromStdString(muzaiten::native::sha256Hex(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(bytes.constData()), static_cast<size_t>(bytes.size()))));
}

inline Object coordinate(const Object &row)
{
    Object result;
    for (auto field : {"source"_L1, "listing"_L1, "source_extension"_L1, "source_account"_L1, "kind"_L1})
        result.insert(field, row[field]);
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

inline md::Value unpack(const QJsonValue &value)
{
    auto raw = QByteArray::fromBase64(value.toString().toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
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
        const auto source = owner["source"_L1].toObject();
        const auto listing = owner.contains("listing"_L1) ? owner["listing"_L1].toObject() : source;
        const auto extension = owner["source_extension"_L1].toString().toStdString();
        const auto account = owner["source_account"_L1].toString().toStdString();
        const auto scope = listing["scope"_L1].toString();
        const bool pub = scope == "public"_L1;
        const Object ambiguous{{"state"_L1, "ambiguous"_L1}};
        const Object excluded{{"state"_L1, "excluded"_L1}};
        if (extension.empty() || account.empty() || !safeKey(source["key"_L1].toString().toStdString())
            || !safeKey(listing["key"_L1].toString().toStdString()) || listing["item"_L1].toString().isEmpty()
            || (!scope.isEmpty() && !pub && scope != "account"_L1 && scope != "unspecified"_L1)
            || (pub && source["scope"_L1] != "public"_L1)) return excluded;
        const auto identity = [&](const Object &ref, std::string_view kind, bool isPublic) {
            sql::Query q(db, R"(SELECT public_id FROM ops_observation_identity
                WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4
                  AND item=?5 AND opaque_key=?6 AND record_kind=?7)",
                isPublic ? 0 : 1, isPublic ? "" : extension, isPublic ? "" : account,
                ref["service"_L1].toString().toStdString(), ref["item"_L1].toString().toStdString(),
                ref["key"_L1].toString().toStdString(), kind);
            return q.next() ? std::string(q.text(0)) : std::string{};
        };
        const auto id = identity(listing, "listing", pub);
        if (id.empty()) return {};
        if (!pub) {
            const auto pin = sql::readListingObservationOwner(db, id);
            if (!pin || pin->extension != extension || pin->account != account) return ambiguous;
        }
        sql::Query binding(db, R"(SELECT r.body,t.public_id FROM identity i JOIN record r ON r.rid=i.rid
            JOIN link_key k ON k.from_rid=i.rid AND k.relation='listing-of' AND k.state=3
            JOIN identity t ON t.rid=k.to_rid JOIN record target ON target.rid=t.rid
            WHERE i.public_id=? AND r.kind='listing' LIMIT 2)", id);
        if (!binding.next()) return {};
        const auto rec = std::string(binding.text(1));
        auto held = md::decodeRecord(binding.bytes(0));
        if (binding.next() || !rec.starts_with("recording_")) return ambiguous;
        const auto subject = identity(source, "recording", source["scope"_L1] == "public"_L1);
        if ((!subject.empty() && subject != rec) || (subject.empty() && source != listing
            && (source["key"_L1] != listing["key"_L1] || source["item"_L1] != listing["item"_L1]
                || source["service"_L1] != listing["service"_L1])))
            return ambiguous;
        if (md::textMember(held, "scope") != (pub ? "public" : "account")
            || md::textMember(held, "key") != listing["key"_L1].toString().toStdString()
            || md::textMember(held, "service") != listing["service"_L1].toString().toStdString())
            return excluded;
        for (auto key : {"extensions", "quality", "form"}) md::eraseMember(held, key);
        Object result{{"state"_L1, "pending"_L1}, {"recording"_L1, QString::fromStdString(rec)},
                      {"listing"_L1, pack(md::encodeRecord(held))}, {"digest"_L1, expected},
                      {"derived"_L1, privateDerived(rec)}};
        sql::Query rows(db, R"(SELECT a.public_id,l.body,e.body
            FROM identity i JOIN record recording ON recording.rid=i.rid AND recording.kind='recording'
            JOIN link_key k ON k.from_rid=i.rid AND k.relation='depicted-by' AND k.state=3
            JOIN link_head h ON h.k=k.k JOIN record l ON l.rid=h.rid
            JOIN identity a ON a.rid=k.to_rid JOIN record art ON art.rid=a.rid AND art.kind='artwork'
            JOIN ops_artwork_index x ON x.artwork_rid=a.rid JOIN record e ON e.rid=x.evidence_rid
            WHERE i.public_id=? ORDER BY a.public_id,h.rid,x.evidence_rid LIMIT 129)", rec);
        Array observations;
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
            const auto raw = pack(rows.bytes(2));
            if (!observations.contains(raw)) observations.append(raw);
        }
        if (!artwork.isEmpty()) {
            result.insert("artwork"_L1, artwork);
            result.insert("digest"_L1, sha);
            result.insert("evidence"_L1, observations);
            result.insert("link"_L1, link);
            result.insert("state"_L1, "matched"_L1);
            result.insert("measured"_L1, measured);
        } else if (denied) result.insert("state"_L1, "excluded"_L1);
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
    for (qsizetype i = 0; i < items.size(); ++i) {
        auto row = items.at(i).toObject();
        if (i < prefix.size()) {
            row.insert("artwork_receipt"_L1, prefix.at(i).toObject().value("artwork_receipt"_L1));
            items.replace(i, row);
            continue;
        }
        const auto input = raw.at(i).toObject();
        const auto image = input["artwork"_L1].toObject();
        const auto expected = image["sha256"_L1].toString().toLower();
        const bool excluded = input["exclude_artwork"_L1].toBool() || image["provisional"_L1].toBool()
            || (image.contains("sha256"_L1) && !isLowerHex64(expected));
        if (!snapshot && !excluded) continue;
        if (row["kind"_L1] != "track"_L1 && row["kind"_L1] != "recording"_L1) continue;
        const auto owner = coordinate(row);
        const auto key = QJsonDocument(Array{owner, expected, excluded}).toJson(QJsonDocument::Compact);
        if (!receipts.contains(key)) {
            auto passage = excluded ? Object{{"state"_L1, "excluded"_L1}} : snapshot->capture(owner, expected);
            QString token;
            if (!passage.isEmpty()) {
                passage.insert("owner"_L1, owner);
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
            row.insert("artwork_receipt"_L1, receipts[key]);
            items.replace(i, row);
        }
    }
}

struct Passage {
    using Key = std::pair<md::RecordKind, std::string>;
    std::map<Key, md::Bytes> records;
    QHash<QString, QString> recordings, listings;
    Object counts{{"matched"_L1, 0}, {"unbound"_L1, 0}, {"ambiguous"_L1, 0}, {"pending"_L1, 0},
                  {"excluded"_L1, 0}, {"placeholder"_L1, 0}, {"palette"_L1, 0}, {"pdq"_L1, 0}};
    void count(QLatin1StringView field) { counts.insert(field, counts[field].toInteger() + 1); }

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
        for (const auto &v : items) {
            const auto row = v.toObject();
            const auto token = row["artwork_receipt"_L1].toString();
            if (token.isEmpty()) { count("unbound"_L1); continue; }
            if (!cache.contains(token)) {
                sql::Query q(archive, "SELECT passage FROM observed_artwork WHERE token=?", token.toStdString());
                if (!q.next()) sql::fail(domain::CoreErrorCode::Rejected, "Missing saved artwork");
                const auto raw = QByteArray(q.text(0).data(), qsizetype(q.text(0).size()));
                if (digest(raw) != token) sql::fail(domain::CoreErrorCode::Rejected, "Damaged saved artwork");
                auto saved = QJsonDocument::fromJson(raw).object();
                const auto sha = saved["digest"_L1].toString();
                // The descriptor pins the original before a signer finishes.
                // An unpinned miss cannot acquire a later edition's image.
                if (snapshot && !saved.value("measured"_L1).toBool() && !sha.isEmpty()
                    && saved.value("state"_L1) != "excluded"_L1) {
                    const auto held = snapshot->capture(saved["owner"_L1].toObject(), sha);
                    if (held["state"_L1] == "matched"_L1 && held["recording"_L1] == saved["recording"_L1]
                        && held["listing"_L1] == saved["listing"_L1]
                        && (!saved.contains("artwork"_L1) || (held["artwork"_L1] == saved["artwork"_L1]
                            && held["link"_L1] == saved["link"_L1]))) {
                        saved.insert("artwork"_L1, held["artwork"_L1]);
                        saved.insert("evidence"_L1, held["evidence"_L1]);
                        saved.insert("link"_L1, held["link"_L1]);
                        saved.insert("state"_L1, "matched"_L1);
                    }
                }
                cache.insert(token, saved);
            }
            const auto saved = cache.value(token);
            if (saved["owner"_L1] != coordinate(row) || saved["state"_L1] == "excluded"_L1) {
                count("excluded"_L1);
                continue;
            }
            if (saved["state"_L1] == "ambiguous"_L1) { count("ambiguous"_L1); continue; }
            const auto rec = saved["recording"_L1].toString();
            if (sharing && (saved["derived"_L1].toBool() || (snapshot && snapshot->privateDerived(rec.toStdString()))))
                throw md::CodecError("PRIV-SHARING-PRIVATE-DERIVED");
            entity(Recording, rec);
            recordings.insert(row["occurrence_id"_L1].toString(), rec);
            if (saved["state"_L1] == "pending"_L1) { count("pending"_L1); continue; }
            bool admitted = false, placeholder = false, palette = false, pdq = false;
            for (const auto &image : saved["evidence"_L1].toArray()) {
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
            if (!admitted) { count("excluded"_L1); continue; }
            auto listing = unpack(saved["listing"_L1]);
            listings.insert(row["occurrence_id"_L1].toString(), QString::fromUtf8(md::textMember(listing, "id")));
            add(Listing, std::move(listing));
            entity(Artwork, saved["artwork"_L1].toString());
            add(Link, unpack(saved["link"_L1]));
            count("matched"_L1);
            if (placeholder) count("placeholder"_L1);
            if (palette) count("palette"_L1);
            if (pdq) count("pdq"_L1);
            if (!placeholder || !palette) count("pending"_L1);
        }
    }
};
} // namespace ObservedArtwork
