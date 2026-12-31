#pragma once

#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/SharingProjection.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace ObservedArtwork {
namespace sql = muzaiten::domain::detail;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
using Db = sql::Database;

// The archive owns its compact passage. The digest in an occurrence is
// only an index into this profile and never grants access to a provider.
inline std::string encoded(const Object &object)
{
    return muzaiten::native::dumpJson(object);
}

inline std::string digest(std::string_view bytes)
{
    return muzaiten::native::sha256Hex(bytes);
}

inline Object coordinate(const Object &row)
{
    Object result = Object::object();
    for (std::string_view field : {"source", "listing", "source_extension", "source_account", "kind"}) {
        if (const auto *v = muzaiten::native::findField(row, field)) {
            result[std::string(field)] = *v;
        }
    }
    return result;
}

inline bool safeKey(std::string_view spelling)
{
    const std::string token = muzaiten::native::trimUnicode(spelling);
    if (token.empty() || token.starts_with("//") || token.find("://") != std::string::npos
        || token.find('\0') != std::string::npos)
        return false;
    const std::size_t colon = token.find(':');
    if (colon != std::string::npos && colon > 0) {
        const auto isAsciiAlpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
        const auto isAsciiAlnum = [&](char c) { return isAsciiAlpha(c) || (c >= '0' && c <= '9'); };
        bool validScheme = isAsciiAlpha(token[0]);
        for (std::size_t i = 1; validScheme && i < colon; ++i) {
            const char c = token[i];
            validScheme = isAsciiAlnum(c) || c == '+' || c == '-' || c == '.';
        }
        if (validScheme) {
            const std::string scheme = muzaiten::native::toLowerAscii(std::string_view(token).substr(0, colon));
            if (scheme == "http" || scheme == "https" || scheme == "file" || scheme == "data"
                || scheme == "blob" || scheme == "ftp")
                return false;
        }
    }
    return true;
}

inline std::string pack(md::ByteView bytes)
{
    return muzaiten::native::toBase64(std::span<const std::uint8_t>(bytes.data(), bytes.size()));
}

inline md::Value unpack(const muzaiten::native::Json &value)
{
    const std::string b64 = muzaiten::native::getString(value).value_or(std::string{});
    const auto raw = muzaiten::native::fromBase64(b64, true);
    if (!raw) throw md::CodecError("Invalid base64 artwork payload");
    return md::decodeRecord({raw->data(), raw->size()});
}

// Keep the generation lease and schema verification of a normal Core reader.
// All joins below run in one read transaction on that installation.
struct Snapshot {
    domain::CoreStore guard;
    Db db;
    explicit Snapshot(const domain::CorePath &path)
        : guard(sql::checkedResult(domain::CoreStore::open(path))),
          db(std::filesystem::path(path.filePath()), false,
             sql::privateFileExists(std::filesystem::path(path.filePath())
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

    Object capture(const Object &owner, const std::string &expected) const
    {
        const auto source = muzaiten::native::getObjectOrEmpty(owner, "source");
        const auto *listingPtr = muzaiten::native::getObject(owner, "listing");
        const auto listing = listingPtr != nullptr ? *listingPtr : source;
        const auto extension = muzaiten::native::getString(owner, "source_extension");
        const auto account = muzaiten::native::getString(owner, "source_account");
        const auto scope = muzaiten::native::getString(listing, "scope");
        const bool pub = scope == "public";
        const Object ambiguous = {{"state", "ambiguous"}};
        const Object excluded = {{"state", "excluded"}};
        if (extension.empty() || account.empty() || !safeKey(muzaiten::native::getString(source, "key"))
            || !safeKey(muzaiten::native::getString(listing, "key")) || muzaiten::native::getString(listing, "item").empty()
            || (!scope.empty() && !pub && scope != "account" && scope != "unspecified")
            || (pub && muzaiten::native::getString(source, "scope") != "public")) return excluded;
        const auto identity = [&](const Object &ref, std::string_view kind, bool isPublic) {
            sql::Query q(db, R"(SELECT public_id FROM ops_observation_identity
                WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4
                  AND item=?5 AND opaque_key=?6 AND record_kind=?7)",
                isPublic ? 0 : 1, isPublic ? "" : extension, isPublic ? "" : account,
                muzaiten::native::getString(ref, "service"), muzaiten::native::getString(ref, "item"),
                muzaiten::native::getString(ref, "key"), kind);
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
        const auto subject = identity(source, "recording", muzaiten::native::getString(source, "scope") == "public");
        if ((!subject.empty() && subject != rec) || (subject.empty() && source != listing
            && (muzaiten::native::getValue(source, "key") != muzaiten::native::getValue(listing, "key")
                || muzaiten::native::getValue(source, "item") != muzaiten::native::getValue(listing, "item")
                || muzaiten::native::getValue(source, "service") != muzaiten::native::getValue(listing, "service"))))
            return ambiguous;
        if (md::textMember(held, "scope") != (pub ? "public" : "account")
            || md::textMember(held, "key") != muzaiten::native::getString(listing, "key")
            || md::textMember(held, "service") != muzaiten::native::getString(listing, "service"))
            return excluded;
        for (auto key : {"extensions", "quality", "form"}) md::eraseMember(held, key);
        Object result = {
            {"state", "pending"},
            {"recording", rec},
            {"listing", pack(md::encodeRecord(held))},
            {"digest", expected},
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
        std::string artwork, link, sha;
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
            auto hex = muzaiten::native::toHex(std::span<const std::uint8_t>(bytes->data(), 32));
            if (!expected.empty() && expected != hex) continue;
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
            const std::string art(rows.text(0));
            if (!artwork.empty() && (artwork != art || sha != hex)) return ambiguous;
            if (link.empty()) link = pack(rows.bytes(1));
            artwork = art;
            sha = hex;
            const auto *sigs = md::member(value, "signatures");
            measured |= md::member(sigs, "placeholder/1") && md::member(sigs, "palette/1");
            const std::string raw = pack(rows.bytes(2));
            if (std::ranges::find(observations, muzaiten::native::Json(raw)) == observations.end())
                observations.push_back(raw);
        }
        if (!artwork.empty()) {
            result["artwork"] = artwork;
            result["digest"] = sha;
            result["evidence"] = std::move(observations);
            result["link"] = link;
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
    std::unordered_map<std::string, std::string> receipts;
    bool ready = false;
    const auto isLowerHex64 = [](std::string_view s) {
        if (s.size() != 64) return false;
        for (const char c : s) {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
        }
        return true;
    };
    const size_t prefixSize = prefix.is_array() ? prefix.size() : 0;
    for (size_t i = 0; i < items.size(); ++i) {
        auto &row = items[i];
        if (!row.is_object()) continue;
        if (i < prefixSize) {
            if (const auto *receipt = muzaiten::native::findField(prefix[i], "artwork_receipt")) {
                row["artwork_receipt"] = *receipt;
            } else {
                row.erase("artwork_receipt");
            }
            continue;
        }
        const auto &input = raw.is_array() && i < raw.size() ? raw[i] : Object::object();
        const auto image = muzaiten::native::getObjectOrEmpty(input, "artwork");
        const auto expected = muzaiten::native::toLowerAscii(muzaiten::native::getString(image, "sha256"));
        const bool excluded = muzaiten::native::getBool(input, "exclude_artwork", false)
            || muzaiten::native::getBool(image, "provisional", false)
            || (image.contains("sha256") && !isLowerHex64(expected));
        if (!snapshot && !excluded) continue;
        const auto rowKind = muzaiten::native::getString(row, "kind");
        if (rowKind != "track" && rowKind != "recording") continue;
        const auto owner = coordinate(row);
        const auto key = muzaiten::native::dumpJson(Array::array({owner, expected, excluded}));
        if (!receipts.contains(key)) {
            auto passage = excluded ? Object{{"state", "excluded"}} : snapshot->capture(owner, expected);
            std::string token;
            if (!passage.empty()) {
                passage["owner"] = owner;
                auto bytes = encoded(passage);
                token = digest(bytes);
                if (!ready) {
                    archive.exec("CREATE TABLE IF NOT EXISTS observed_artwork(token TEXT PRIMARY KEY,passage TEXT NOT NULL)");
                    ready = true;
                }
                sql::write(archive, "INSERT OR IGNORE INTO observed_artwork VALUES(?,?)", token, bytes);
            }
            receipts.emplace(key, std::move(token));
        }
        if (!receipts[key].empty()) {
            row["artwork_receipt"] = receipts[key];
        }
    }
}

struct Passage {
    using Key = std::pair<md::RecordKind, std::string>;
    std::map<Key, md::Bytes> records;
    std::unordered_map<std::string, std::string> recordings, listings;
    Object counts = {{"matched", 0}, {"unbound", 0}, {"ambiguous", 0}, {"pending", 0},
                     {"excluded", 0}, {"placeholder", 0}, {"palette", 0}, {"pdq", 0}};
    void count(std::string_view field)
    {
        counts[std::string(field)] = muzaiten::native::getInt64(counts, field, 0) + 1;
    }

    void add(md::RecordKind kind, md::Value body)
    {
        auto key = Key{kind, std::string(md::textMember(body, "id"))};
        if (!records.contains(key)) records.emplace(std::move(key), md::encodeNamed(kind, body));
    }

    void entity(md::RecordKind kind, const std::string &id)
    {
        auto body = md::object();
        md::setMember(body, "id", md::stringValue(id));
        add(kind, std::move(body));
    }

    void select(const Db &archive, const AppPaths::Profile &profile, const Array &items, bool sharing, bool includePersonal)
    {
        using enum md::RecordKind;
        std::unordered_map<std::string, Object> cache;
        const auto snapshot = Snapshot::open(profile);
        if (!items.is_array()) return;
        for (const auto &row : items) {
            if (!row.is_object()) { count("unbound"); continue; }
            const auto token = muzaiten::native::getString(row, "artwork_receipt");
            if (token.empty()) { count("unbound"); continue; }
            if (!cache.contains(token)) {
                sql::Query q(archive, "SELECT passage FROM observed_artwork WHERE token=?", token);
                if (!q.next()) sql::fail(domain::CoreErrorCode::Rejected, "Missing saved artwork");
                const std::string_view raw = q.text(0);
                if (digest(raw) != token) sql::fail(domain::CoreErrorCode::Rejected, "Damaged saved artwork");
                auto parsedSaved = muzaiten::native::parseJsonObject(raw);
                auto saved = parsedSaved ? std::move(*parsedSaved) : Object::object();
                const auto sha = muzaiten::native::getString(saved, "digest");
                // The descriptor pins the original before a signer finishes.
                // An unpinned miss cannot acquire a later edition's image.
                if (snapshot && !muzaiten::native::getBool(saved, "measured", false) && !sha.empty()
                    && muzaiten::native::getString(saved, "state") != "excluded") {
                    const auto held = snapshot->capture(muzaiten::native::getObjectOrEmpty(saved, "owner"), sha);
                    if (muzaiten::native::getString(held, "state") == "matched"
                        && muzaiten::native::getValue(held, "recording") == muzaiten::native::getValue(saved, "recording")
                        && muzaiten::native::getValue(held, "listing") == muzaiten::native::getValue(saved, "listing")
                        && (!saved.contains("artwork")
                            || (muzaiten::native::getValue(held, "artwork") == muzaiten::native::getValue(saved, "artwork")
                                && muzaiten::native::getValue(held, "link") == muzaiten::native::getValue(saved, "link")))) {
                        saved["artwork"] = muzaiten::native::getValue(held, "artwork");
                        saved["evidence"] = muzaiten::native::getValue(held, "evidence");
                        saved["link"] = muzaiten::native::getValue(held, "link");
                        saved["state"] = "matched";
                    }
                }
                cache.emplace(token, std::move(saved));
            }
            const auto &saved = cache.at(token);
            if (muzaiten::native::getValue(saved, "owner") != coordinate(row)
                || muzaiten::native::getString(saved, "state") == "excluded") {
                count("excluded");
                continue;
            }
            if (muzaiten::native::getString(saved, "state") == "ambiguous") { count("ambiguous"); continue; }
            const auto rec = muzaiten::native::getString(saved, "recording");
            if (sharing && (muzaiten::native::getBool(saved, "derived", false)
                            || (snapshot && snapshot->privateDerived(rec))))
                throw md::CodecError("PRIV-SHARING-PRIVATE-DERIVED");
            entity(Recording, rec);
            recordings[muzaiten::native::getString(row, "occurrence_id")] = rec;
            if (muzaiten::native::getString(saved, "state") == "pending") { count("pending"); continue; }
            bool admitted = false, placeholder = false, palette = false, pdq = false;
            for (const auto &image : muzaiten::native::getArrayOrEmpty(saved, "evidence")) {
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
            auto listing = unpack(muzaiten::native::getValue(saved, "listing"));
            listings[muzaiten::native::getString(row, "occurrence_id")] = std::string(md::textMember(listing, "id"));
            add(Listing, std::move(listing));
            entity(Artwork, muzaiten::native::getString(saved, "artwork"));
            add(Link, unpack(muzaiten::native::getValue(saved, "link")));
            count("matched");
            if (placeholder) count("placeholder");
            if (palette) count("palette");
            if (pdq) count("pdq");
            if (!placeholder || !palette) count("pending");
        }
    }
};
} // namespace ObservedArtwork
