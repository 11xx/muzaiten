#include "ReaderRules.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <set>

namespace muzaiten::musicdata {
namespace {

using namespace std::string_view_literals;
using enum RecordKind;

struct Classification { std::string_view name, category; };
struct Relation { std::string_view name, from, to, category; };
struct MemberClass { std::string_view name, path, category; };
struct Namespace { std::string_view name, subject, format; bool authority; };
struct Vocabulary { std::string_view name, field, values; };
struct Markable { std::string_view name, path; };
struct RegisteredService { std::string_view name, displayName; };
struct RegisteredServiceItem {
    std::string_view service, item, subject, keyPattern, keyRegex, keyFormat;
};

#include "Semantics.inc"

template<class T, std::size_t Size>
const T *lookup(const T (&entries)[Size], std::string_view name)
{
    const auto found = std::ranges::find(entries, name, &T::name);
    return found == std::end(entries) ? nullptr : found;
}

std::string_view category(std::span<const Classification> table, std::string_view key,
                          std::string_view fallback)
{
    const auto found = std::ranges::find(table, key, &Classification::name);
    return found == table.end() ? fallback : found->category;
}

bool regex(std::string_view value, const char *pattern)
{
    // The expressions are fixed lexical grammars. A match engine limit is local.
    std::unique_ptr<GRegex, decltype(&g_regex_unref)> rule(
        g_regex_new(pattern, G_REGEX_RAW, G_REGEX_MATCH_DEFAULT, nullptr), g_regex_unref);
    requireRule(bool(rule), "RESOURCE-REFUSED");
    GError *error = nullptr;
    const auto matches = g_regex_match_full(rule.get(), value.empty() ? "" : value.data(),
        static_cast<gssize>(value.size()), 0, G_REGEX_MATCH_DEFAULT, nullptr, &error);
    if (error) {
        g_error_free(error);
        throw CodecError("RESOURCE-REFUSED");
    }
    return matches;
}

bool lexical(const Value *value, const char *pattern)
{
    const auto *spelling = get<std::string>(value);
    return !spelling || regex(*spelling, pattern);
}

constexpr auto serviceScheme = R"(\A[a-z0-9]+(?:[.-][a-z0-9]+)*/[a-z][a-z0-9-]*\z)";
constexpr auto uuidPattern = R"(\A[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}\z)";

bool digit(char c) { return c >= '0' && c <= '9'; }
char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }
char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - ('a' - 'A')) : c; }

bool canonicalValue(std::string_view format, std::string_view value)
{
    if (format == "uuid")
        return value.size() == 36 && regex(value, uuidPattern)
            && value != "00000000-0000-0000-0000-000000000000";
    if (format == "isrc")
        return value.size() == 12 && regex(value, R"(\A[A-Z]{2}[A-Z0-9]{3}[0-9]{7}\z)");
    if (format == "gtin-13") {
        if (value.size() != 13 || !std::ranges::all_of(value, digit))
            return false;
        int sum = 0;
        for (std::size_t i = 0; i < value.size(); ++i)
            sum += (value[i] - '0') * (i % 2 ? 3 : 1);
        return sum % 10 == 0;
    }
    if (format == "iswc") {
        if (value.size() != 11 || value.front() != 'T'
            || !std::ranges::all_of(value.substr(1), digit) || value.substr(1, 9) == "000000000")
            return false;
        int sum = 1 + value.back() - '0';
        for (int i = 1; i <= 9; ++i)
            sum += i * (value[static_cast<std::size_t>(i)] - '0');
        return sum % 10 == 0;
    }
    return false;
}

const Namespace *namespaceForScheme(std::string_view scheme)
{
    for (const auto &entry : identifierNamespaces) {
        if (std::ranges::equal(scheme, entry.name, {}, lower))
            return &entry;
    }
    return nullptr;
}

bool barcodeAlias(std::string_view scheme)
{
    return std::ranges::equal(scheme, std::string_view("upc"), {}, lower)
        || std::ranges::equal(scheme, std::string_view("ean"), {}, lower);
}

struct ExternalKey {
    std::string_view scheme, value;
    explicit ExternalKey(std::string_view key)
    {
        if (const auto colon = key.find(':'); colon != key.npos) {
            scheme = key.substr(0, colon);
            value = key.substr(colon + 1);
        }
    }
    bool valid() const { return !scheme.empty() && !value.empty(); }
    const Namespace *standard() const { return namespaceForScheme(scheme); }
    bool canonical(const Namespace &entry) const
    {
        return scheme == entry.name && canonicalValue(entry.format, value);
    }
    std::optional<std::string> normalizedValue(const Namespace &entry) const
    {
        std::string normalized;
        normalized.reserve(36);
        if (entry.format == "gtin-13" && value.size() == 12)
            normalized += '0';
        for (char c : value) {
            if ((entry.format == "isrc" || entry.format == "iswc") && c == '-')
                continue;
            if (entry.format == "iswc" && c == '.')
                continue;
            if (normalized.size() == 36)
                return std::nullopt;
            normalized += entry.format == "uuid" ? lower(c) : entry.format == "isrc" ? upper(c) : c;
        }
        if (!canonicalValue(entry.format, normalized))
            return std::nullopt;
        return normalized;
    }
};

bool hasText(const Value *value)
{
    return get<std::string>(value) != nullptr;
}

bool nothing(const Value &value)
{
    return std::holds_alternative<std::monostate>(value.data);
}

bool increasing(const Value::Array &array)
{
    return std::ranges::adjacent_find(array, std::greater_equal<>{}, asText) == array.end();
}

bool distinct(const Value::Array &array, bool nonempty = false)
{
    std::vector<std::string_view> sorted;
    sorted.reserve(array.size());
    for (const auto &item : array) {
        const auto value = asText(item);
        if (nonempty && value.empty())
            return false;
        sorted.push_back(value);
    }
    std::ranges::sort(sorted);
    return std::ranges::adjacent_find(sorted) == sorted.end();
}

bool validDate(std::string_view value)
{
    const auto decimal = [](std::string_view part) {
        int result = 0;
        std::from_chars(part.data(), part.data() + part.size(), result);
        return result;
    };
    const int year = decimal(value.substr(0, 4));
    const int month = value.size() >= 7 ? decimal(value.substr(5, 2)) : 1;
    const int day = value.size() == 10 ? decimal(value.substr(8, 2)) : 1;
    return year > 0 && std::chrono::year_month_day(std::chrono::year(year),
        std::chrono::month(static_cast<unsigned>(month)), std::chrono::day(static_cast<unsigned>(day))).ok();
}

bool metadataField(std::string_view subject, std::string_view field)
{
    if (oneOf(field, "genres|identifiers|alternates"))
        return true;
    if (subject == "artist")
        return field == "name";
    if (oneOf(field, "title|credits|contributors|language|script"))
        return true;
    if (subject == "work")
        return false;
    if (oneOf(field, "released|original_released|labels|explicit|version|copyright"))
        return true;
    if (subject == "release")
        return oneOf(field, "catalogue_numbers|country|release_types|replaygain");
    if (subject == "release_group")
        return field == "release_types";
    return oneOf(field, "duration_ms|replaygain") || (subject == "track" && field == "medium_format");
}

void metadata(const Value &body, const Value &value, bool catalogue)
{
    constexpr auto rule = "METADATA-SHAPE";
    if (catalogue) {
        const auto key = textMember(value, "key");
        requireRule(!key.empty() && !key.contains("://"), rule);
        const auto *supplier = get<std::string>(member(value, "supplier"));
        requireRule(!supplier || !supplier->empty(), rule);
    } else {
        for (const auto &[key, source] : *get<Value::Map>(member(value, "source")))
            requireRule(!asText(source).empty(), rule);
    }
    const auto &fields = *member(value, "fields");
    for (const auto &[name, field] : std::get<Value::Map>(fields.data))
        requireRule(metadataField(prefix(textMember(body, "subject")), asText(name)), rule);
    for (const auto &contributor : items(member(fields, "contributors"))) {
        const auto &roles = items(member(contributor, "roles"));
        requireRule(!roles.empty(), rule);
        for (const auto &role : roles)
            requireRule(!textMember(role, "role").empty() || !textMember(role, "text").empty(), rule);
    }
    for (const auto name : {"released", "original_released"}) {
        if (const auto *date = get<std::string>(member(fields, name)))
            requireRule(validDate(*date), rule);
    }
    requireRule(!text(member(member(fields, "replaygain"), "peak")).starts_with('-'), rule);
    const auto &identifiers = items(member(fields, "identifiers"));
    requireRule(increasing(identifiers), rule);
    for (const auto &id : identifiers) {
        const ExternalKey key(asText(id));
        const auto *standard = key.standard();
        requireRule(key.valid() && (!standard || key.canonical(*standard) || !key.normalizedValue(*standard)), rule);
    }
    constexpr auto script = R"(\A[A-Z][a-z]{3}\z)";
    requireRule(lexical(member(fields, "country"), R"(\A[A-Z]{2}\z)")
        && lexical(member(fields, "language"), R"(\A[a-z]{3}\z)")
        && lexical(member(fields, "script"), script), rule);
    for (const auto &alternate : items(member(fields, "alternates")))
        requireRule(!textMember(alternate, "text").empty()
            && lexical(member(alternate, "locale"), R"(\A[A-Za-z]{2,8}(?:-[A-Za-z0-9]{1,8})*\z)")
            && lexical(member(alternate, "script"), script), rule);
    for (const auto name : {"catalogue_numbers", "release_types"})
        requireRule(distinct(items(member(fields, name)), true), rule);
    const auto *medium = get<std::string>(member(fields, "medium_format"));
    requireRule(!medium || !medium->empty(), rule);
}

void artwork(const Value &body, const Value &value, bool catalogue)
{
    constexpr auto rule = "ARTWORK-OBSERVATION";
    for (const auto name : {"width", "height"}) {
        if (const auto *number = get<std::uint64_t>(member(value, name)))
            requireRule(*number != 0, rule);
    }
    if (catalogue) {
        const auto *ref = member(member(body, "attribution"), "ref");
        const auto key = textMember(value, "key");
        requireRule((hasText(ref) || marked(ref)) && !key.empty() && !key.contains("://"), rule);
    }
    const auto *signatures = member(value, "signatures");
    if (const auto *data = get<Bytes>(member(signatures, "pdq/2")))
        requireRule(data->size() == 33 && data->back() <= 100, rule);
    if (const auto *data = get<Bytes>(member(signatures, "placeholder/1"))) {
        requireRule(data->size() >= 6 && !((*data)[2] & 128), rule);
        const int side = std::max(3, (*data)[3] & 7);
        const bool landscape = ((*data)[4] & 128) != 0;
        const int width = landscape ? 7 : side;
        const int height = landscape ? side : 7;
        int coefficients = 9;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                coefficients += x * height < width * (height - y);
        requireRule(data->size() == static_cast<std::size_t>(6 + (coefficients + 1) / 2), rule);
    }
    if (const auto *data = get<Bytes>(member(signatures, "palette/1"))) {
        requireRule(!data->empty() && data->front() >= 1 && data->front() <= 5
            && data->size() == 1U + 8U * data->front(), rule);
        unsigned sum = 0;
        for (std::size_t at = 1; at < data->size(); at += 8)
            sum += 256U * (*data)[at + 6] + (*data)[at + 7];
        requireRule(sum == 1024, rule);
    }
}

void evidence(const Value &body)
{
    const auto name = textMember(body, "kind");
    const auto &value = *member(body, "value");
    if (oneOf(name, "qualified/1|audio-match/1|authority-resolution/1|entry/1"))
        requireRule(member(body, "origin"), "EVIDENCE-ORIGIN");
    for (const auto &entry : vocabulary) {
        if (entry.name != name)
            continue;
        if (entry.field == "outcome" || entry.field == "basis") {
            requireRule(oneOf(textMember(value, entry.field), entry.values), "EVIDENCE-SHAPE");
        } else {
            const auto [array, field] = entry.field == "member_outcome" ? std::pair{"members", "outcome"}
                : entry.field == "coverage_status" ? std::pair{"coverage", "status"} : std::pair{"inputs", "state"};
            for (const auto &item : items(member(value, array)))
                requireRule(oneOf(textMember(item, field), entry.values), "EVIDENCE-SHAPE");
        }
    }
    if (name == "provider-sighting/1")
        requireRule(!items(member(value, "differs")).empty(), "EVIDENCE-SHAPE");
    if (name == "audio-match/1")
        requireRule(isKindName(textMember(value, "method")), "EVIDENCE-SHAPE");
    if (name == "entry/1") {
        if (const auto *run = get<std::string>(member(value, "run")))
            requireRule(prefix(*run) == "run", "EVIDENCE-SHAPE");
    }
    if (name == "collection-reading/1")
        requireRule(distinct(items(member(value, "members"))), "EVIDENCE-SHAPE");
    if (oneOf(name, "catalogue-metadata/1|private-metadata/1"))
        metadata(body, value, name == "catalogue-metadata/1");
    if (oneOf(name, "catalogue-image/1|private-image/1"))
        artwork(body, value, name == "catalogue-image/1");
    if (name == "authority-resolution/1") {
        constexpr auto rule = "AUTHORITY-RESOLUTION";
        const ExternalKey requested(textMember(value, "requested"));
        const auto *standard = requested.standard();
        requireRule(standard && standard->authority && requested.canonical(*standard)
            && prefix(textMember(body, "subject")) == standard->subject, rule);
        const auto outcome = textMember(value, "outcome");
        if (oneOf(outcome, "same|redirect")) {
            const ExternalKey resolved(textMember(value, "resolved"));
            requireRule(resolved.canonical(*standard)
                && ((resolved.value == requested.value) == (outcome == "same")), rule);
        } else {
            requireRule(oneOf(outcome, "not-found|unavailable") && !member(value, "resolved"), rule);
        }
    }
    const auto &attribution = *member(body, "attribution");
    if (textMember(body, "class") != "private" && category(kindClasses, name, {}) != "private") {
        const auto scope = textMember(attribution, "scope");
        requireRule(scope != "private", "PRIV-ATTRIBUTION-KEY");
        if (const auto *spelling = get<std::string>(member(attribution, "key"))) {
            const ExternalKey key(*spelling);
            const auto *standard = key.standard();
            requireRule(key.valid() && ((standard && key.canonical(*standard))
                || (scope == "public" && regex(key.scheme, serviceScheme))), "PRIV-ATTRIBUTION-KEY");
        }
    }
}

void link(const Value &body)
{
    const auto state = textMember(body, "state");
    requireRule(oneOf(state, "accepted|candidate|disputed|rejected|retracted"), "ASSERT-STATE-VALUE");
    const auto relation = textMember(body, "relation");
    requireRule(!relation.empty(), "ASSERT-RELATION-SHAPE");
    if (const auto *rule = member(body, "rule"))
        requireRule(isKindName(asText(*rule)), "LINK-RULE");
    const auto from = textMember(body, "from");
    const auto to = textMember(body, "to");
    if (aliasRelation(relation)) {
        requireRule(prefix(from) == prefix(to), "SAMEAS-KIND");
        requireRule(from < to, "SAMEAS-ORDER");
        requireRule(relation != "same-as" || !oneOf(prefix(from), "listen|listener"), "ALIAS-KIND");
    }
    const auto *derived = member(body, "private_derived");
    const auto *sensitivity = member(body, "sensitivity");
    const bool flagged = text(sensitivity) == "private-derived";
    if (flagged || hasText(derived))
        requireRule(flagged && (text(derived) == from || text(derived) == to), "SAMEAS-PRIVATE-CANONICAL");
    if (marked(sensitivity) || marked(derived))
        requireRule(marked(sensitivity) && marked(derived), "SAMEAS-PRIVATE-CANONICAL");
    if (const auto *registered = lookup(relations, relation)) {
        const auto target = relation == "identified-by" ? "key"sv : prefix(to);
        requireRule((registered->from == "*" || oneOf(prefix(from), registered->from))
            && (registered->to == "*" || oneOf(target, registered->to)), "ASSERT-RELATION-SHAPE");
    }
    if (relation == "identified-by") {
        const ExternalKey key(to);
        requireRule(key.valid(), "ASSERT-RELATION-SHAPE");
        const auto *standard = key.standard();
        if (standard && state == "accepted")
            requireRule(key.canonical(*standard) && prefix(from) == standard->subject, "IDENTIFIER-PROFILE");
    }
    if (relation == "similar-cover") {
        const auto &cites = items(member(body, "cites"));
        requireRule(from < to && textMember(body, "rule") == "pdq-close/2" && cites.size() == 2
            && asText(cites[0]) != asText(cites[1]), "ARTWORK-SIMILAR");
        for (const auto &cite : cites)
            requireRule(prefix(asText(cite)) == "evidence", "ID-KIND");
    }
}

void listen(const Value &body)
{
    requireRule(oneOf(textMember(body, "witness"), "native-player|manual|provider-row|receipt|bridge"),
        "LISTEN-WITNESS");
    const auto &time = *member(body, "at");
    const auto precision = textMember(time, "precision");
    const auto *utc = member(time, "utc");
    const bool hasTextTime = member(time, "text") != nullptr;
    const bool exactSecond = utc && (get<std::uint64_t>(utc)
        ? *get<std::uint64_t>(utc) % 1000 == 0
        : get<Negative>(utc)->argument % 1000 == 999);
    const bool knownTime = (precision == "millisecond" && utc) || (precision == "second" && exactSecond)
        || (oneOf(precision, "minute|hour") && exactSecond && hasTextTime)
        || (precision == "day" && !utc && hasTextTime) || (precision == "unknown" && !utc);
    requireRule(knownTime && oneOf(textMember(time, "anchor"), "start|end|submission|unknown"), "LISTEN-TIME");
    if (const auto *source = member(body, "source"); get<Value::Map>(source)) {
        const bool file = member(source, "file") != nullptr;
        const bool listing = member(source, "listing") != nullptr;
        requireRule(file != listing && (listing || !member(source, "connection")), "LISTEN-SOURCE");
    }
}

std::string_view baseClass(std::string_view kind, const Value &body)
{
    if (kind == "listing" && textMember(body, "scope") == "account")
        return "private";
    if (kind == "link") {
        const auto *relation = lookup(relations, textMember(body, "relation"));
        return relation ? relation->category : "unclassified";
    }
    if (kind == "evidence" || kind == "annotation")
        return category(kindClasses, textMember(body, "kind"), "unclassified");
    if (kind == "ext")
        return "unclassified";
    return category(recordClasses, kind, "public");
}

std::string_view memberClass(std::string_view kind, std::string_view field, std::string_view fallback)
{
    if (field == "id")
        return "public";
    if (field == "extensions")
        return "unclassified";
    for (const auto &entry : memberClasses) {
        if (entry.name == kind && (entry.path == field || entry.path == "*"))
            return entry.category;
    }
    return oneOf(fallback, "private|personal") ? fallback : "unclassified";
}

std::string_view profileClass(RecordKind kind, const Value &body, ValueProfile profile, std::string_view core)
{
    return profile == ValueProfile::Muzaiten && (kind == RecordKind::Evidence
        || kind == RecordKind::Annotation || kind == RecordKind::Ext)
        ? category(profileClasses, textMember(body, "kind"), core) : core;
}

std::string_view privacyTable(RecordKind kind, const Value &body)
{
    if (kind == RecordKind::Header && textMember(body, "format") != "mzt")
        return textMember(body, "format") == "mhm" ? "mhm-header" : "mlb-header";
    return recordName(kind);
}

bool opaqueMember(RecordKind kind, std::string_view field)
{
    return field == "value" && (kind == RecordKind::Evidence || kind == RecordKind::Ext);
}

bool omittedMember(const Value &value, bool opaque = false)
{
    return nothing(value) || (!opaque && isWithheld(value));
}

std::string_view privacyMember(RecordKind kind, const Value &body,
    std::string_view field, std::string_view selected)
{
    if (field == "value") {
        if (kind == RecordKind::Evidence && textMember(body, "kind") == "claim/1") {
            const auto subject = prefix(textMember(body, "subject"));
            return memberClass(subject, text(member(member(body, "value"), "member")),
                category(recordClasses, subject, "public"));
        }
        if (kind == RecordKind::Evidence || kind == RecordKind::Annotation || kind == RecordKind::Ext)
            return selected;
    }
    return memberClass(privacyTable(kind, body), field, selected);
}

template<class Visit>
void privacyPaths(RecordKind kind, const Value &body, std::string_view field, const Visit &visit)
{
    auto table = privacyTable(kind, body);
    auto parent = field;
    const auto name = textMember(body, "kind");
    const bool claim = kind == RecordKind::Evidence && name == "claim/1" && field == "value";
    if (claim) {
        table = prefix(textMember(body, "subject"));
        parent = text(member(member(body, "value"), "member"));
    }
    for (const auto &entry : memberClasses) {
        const auto dot = entry.path.find('.');
        if (entry.name == table && dot != entry.path.npos && entry.path.substr(0, dot) == parent)
            visit(entry, entry.path.substr(dot + 1), claim);
    }
    if (kind == RecordKind::Evidence && !claim) {
        for (const auto &entry : kindMembers) {
            const auto dot = entry.path.find('.');
            if (entry.name == name && dot != entry.path.npos && entry.path.substr(0, dot) == field)
                visit(entry, entry.path.substr(dot + 1), false);
        }
    }
}

template<class Check>
void checkPath(const Value &value, std::string_view path, bool opaque, const Check &check)
{
    if (path.empty()) {
        if (!nothing(value) && (opaque || !isWithheld(value)))
            check();
        return;
    }
    const auto dot = path.find('.');
    const auto name = path.substr(0, dot);
    const auto children = dot == path.npos ? std::string_view{} : path.substr(dot + 1);
    if (name == "*") {
        for (const auto &child : items(&value))
            checkPath(child, children, opaque, check);
    } else if (const auto *child = member(value, name)) {
        checkPath(*child, children, opaque, check);
    }
}

}

Sha256::Sha256() : hash(g_checksum_new(G_CHECKSUM_SHA256), g_checksum_free)
{
    requireRule(bool(hash), "RESOURCE-REFUSED");
}

void Sha256::add(ByteView bytes)
{
    if (!bytes.empty())
        g_checksum_update(hash.get(), bytes.data(), static_cast<gssize>(bytes.size()));
}

void Sha256::addIndex(std::uint64_t value)
{
    std::array<std::uint8_t, 8> bytes;
    for (unsigned i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(value >> (i * 8));
    add(bytes);
}

void Sha256::addText(std::string_view value)
{
    addIndex(value.size());
    add({reinterpret_cast<const std::uint8_t *>(value.data()), value.size()});
}

Digest Sha256::finish()
{
    Digest digest;
    gsize size = digest.size();
    g_checksum_get_digest(hash.get(), digest.data(), &size);
    return digest;
}

Digest valueDigest(const Value &value)
{
    Sha256 hash;
    hash.add(encodeRecord(value));
    return hash.finish();
}

std::string_view identifierNamespace(std::string_view key)
{
    return ExternalKey(key).scheme;
}

std::string normalizeIdentifierNamespace(std::string_view name)
{
    if (const auto *standard = namespaceForScheme(name))
        return std::string(standard->name);
    return barcodeAlias(name) ? "barcode" : std::string(name);
}

std::string_view identifierSubjectKind(std::string_view key)
{
    const auto *standard = ExternalKey(key).standard();
    return standard ? standard->subject : std::string_view{};
}

std::optional<std::string> normalizeIdentifier(std::string_view spelling, bool query)
{
    ExternalKey key(spelling);
    if (!key.valid())
        return std::nullopt;
    if (query && barcodeAlias(key.scheme))
        key.scheme = "barcode";
    const auto *standard = key.standard();
    if (!standard)
        return std::string(spelling);
    if (auto value = key.normalizedValue(*standard))
        return std::string(standard->name) + ':' + *value;
    return std::nullopt;
}

bool isMetadataField(std::string_view subject, std::string_view field)
{
    return metadataField(subject, field);
}

bool isCatalogueSource(std::string_view service, std::string_view item)
{
    return regex(service, R"(\A[a-z0-9]+(?:[.-][a-z0-9]+)*\z)")
        && (item.empty() || regex(item, R"(\A[a-z][a-z0-9-]*\z)"));
}

namespace {
const RegisteredServiceItem *lookupServiceItem(std::string_view service, std::string_view item)
{
    for (const auto &entry : registeredServiceItems) {
        if (entry.service == service && entry.item == item)
            return &entry;
    }
    return nullptr;
}
}

bool isRegisteredService(std::string_view service)
{
    return lookup(registeredServices, service) != nullptr;
}

std::optional<ServiceItemProfile> registeredServiceItem(std::string_view service, std::string_view item)
{
    const auto *entry = lookupServiceItem(service, item);
    if (!entry) return std::nullopt;
    return ServiceItemProfile{entry->service, entry->item, entry->subject, entry->keyPattern};
}

bool matchesRegisteredServiceKey(std::string_view service, std::string_view item, std::string_view key)
{
    if (key.empty() || key.contains("://"))
        return false;
    const auto *entry = lookupServiceItem(service, item);
    if (!entry)
        return false;
    if (!entry->keyRegex.empty())
        return regex(key, entry->keyRegex.data());
    if (!entry->keyFormat.empty())
        return canonicalValue(entry->keyFormat, key);
    return false;
}

std::optional<ServiceItemProfile> matchRegisteredServiceIdentifier(
    std::string_view identifier, std::string_view *keyOut)
{
    const ExternalKey parsed(identifier);
    if (!parsed.valid())
        return std::nullopt;
    const auto slash = parsed.scheme.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= parsed.scheme.size()
        || parsed.scheme.find('/', slash + 1) != std::string_view::npos)
        return std::nullopt;
    const auto service = parsed.scheme.substr(0, slash);
    const auto item = parsed.scheme.substr(slash + 1);
    const auto profile = registeredServiceItem(service, item);
    if (!profile || !matchesRegisteredServiceKey(service, item, parsed.value))
        return std::nullopt;
    if (keyOut)
        *keyOut = parsed.value;
    return profile;
}

bool oneOf(std::string_view value, std::string_view choices)
{
    while (!choices.empty()) {
        const auto split = choices.find('|');
        if (value == choices.substr(0, split))
            return true;
        if (split == choices.npos)
            break;
        choices.remove_prefix(split + 1);
    }
    return false;
}

bool aliasRelation(std::string_view relation)
{
    return oneOf(relation, "same-as|same-listen|same-listener");
}

bool referenceRelation(std::string_view relation)
{
    return relation != "identified-by" && lookup(relations, relation);
}

bool markableMember(std::string_view kind, std::string_view path)
{
    return std::ranges::any_of(markableMembers, [&](const auto &entry) {
        return entry.name == kind && entry.path == path;
    });
}

bool witnessMatches(std::string_view history, std::string_view witness)
{
    return (history == "native" && oneOf(witness, "native-player|manual"))
        || (history == "imported" && witness == "provider-row") || (history == "received" && witness == "receipt")
        || (history == "bridge" && oneOf(witness, "bridge|manual"));
}

void checkSemanticRecord(RecordKind kind, const Value &body)
{
    if (kind == Link || kind == Annotation) {
        const auto id = textMember(body, "id");
        requireRule(std::ranges::find(items(member(body, "supersedes")), id, asText)
            == items(member(body, "supersedes")).end(), "ASSERT-SUPERSEDES-SELF");
    }
    switch (kind) {
    case Listing:
        requireRule(oneOf(textMember(body, "scope"), "public|account"), "REC-SCHEMA");
        break;
    case Mark:
        if (const auto *span = member(body, "span")) {
            if (get<Value::Map>(span) || marked(span))
                requireRule(oneOf(prefix(textMember(body, "subject")), "recording|occurrence"), "MARK-SPAN");
            if (get<Value::Map>(span)) {
                const auto *at = get<std::uint64_t>(member(span, "at_ms"));
                const auto *end = get<std::uint64_t>(member(span, "end_ms"));
                if (end)
                    requireRule(at && *end > *at, "MARK-SPAN");
            }
        }
        break;
    case Evidence:
        evidence(body);
        break;
    case Link:
        link(body);
        break;
    case Annotation: {
        const auto state = textMember(body, "state");
        requireRule(oneOf(state, "set|cleared|erased") && ((state == "set") == bool(member(body, "value"))),
            "ASSERT-STATE-VALUE");
        const auto name = textMember(body, "kind");
        if (state == "erased" && oneOf(name, "excluded/1|membership/1"))
            throw CodecError(name == "excluded/1" ? "EXCLUDED-STATE" : "MEMBERSHIP-STATE");
        break;
    }
    case Occurrence:
    case Former: {
        const auto status = textMember(body, "status");
        requireRule(oneOf(status, "resolved|unresolved|missing"), "REC-SCHEMA");
        const bool hasRecording = hasText(member(body, "recording"));
        requireRule(status != "resolved" || hasRecording, "OCC-RESOLVED-NO-RECORDING");
        requireRule(status == "resolved" || !hasRecording, "OCC-UNRESOLVED-RECORDING");
        break;
    }
    case History:
        requireRule(oneOf(textMember(body, "kind"), "native|imported|received|bridge"), "LISTEN-WITNESS");
        break;
    case Listen:
        listen(body);
        break;
    case Collection: {
        const auto meaning = textMember(body, "meaning");
        const auto &admits = items(member(body, "admits"));
        requireRule((oneOf(meaning, "saved|liked|followed|purchased|wished|owned|uploaded") || isOwnedToken(meaning))
            && !admits.empty() && increasing(admits) && std::ranges::all_of(admits, [](const Value &kindValue) {
                return oneOf(asText(kindValue), "artist|recording|release");
            }), "COLLECTION-ADMITS");
        break;
    }
    case Member:
        requireRule(hasText(member(body, "subject")) || get<Value::Map>(member(body, "display")), "MEMBER-SUBJECT");
        break;
    default:
        break;
    }
}

SharingRules::SharingRules(const Value &header, Carrier carrier)
    : sharing(textMember(header, "profile") == "sharing")
{
    if (!sharing) {
        requireRule(!member(header, "projection"), "PRIV-PROJECTION-ON-PRIVATE");
        return;
    }
    for (const auto &entry : items(member(member(header, "projection"), "included"))) {
        const auto name = asText(entry);
        requireRule(oneOf(name, "public|personal|unclassified"), "PRIV-SHARING-UNDECLARED");
        policy.personal |= name == "personal";
        policy.unclassified |= name == "unclassified";
    }
    if (carrier != Carrier::Mzt) {
        const auto &coverage = *member(header, "coverage");
        requireRule(textMember(coverage, "current_state") == "partial"
            && std::ranges::none_of(items(member(header, "omissions")), [](const Value &entry) {
                return member(entry, "count") != nullptr;
            }), "PRIV-SHARING-COVERAGE");
    }
}

bool SharePolicy::admits(std::string_view classification) const
{
    return classification == "public" || (classification == "personal" && personal)
        || (classification == "unclassified" && unclassified);
}

Digest linkKey(const Value &body)
{
    return linkKey(textMember(body, "from"), textMember(body, "relation"), textMember(body, "to"));
}

Digest linkKey(std::string_view from, std::string_view relation, std::string_view to)
{
    Sha256 hash;
    hash.addText("link");
    hash.addText(from);
    hash.addText(relation);
    hash.addText(to);
    return hash.finish();
}

bool privateDerived(const Value &link)
{
    return textMember(link, "sensitivity") == "private-derived" || hasText(member(link, "private_derived"));
}

Value withholding(std::string_view classification)
{
    return {Tag{1835300712, std::make_unique<Value>(Value{std::string(classification)})}};
}

namespace {

bool removeRecord(RecordKind kind, const Value &body)
{
    return kind == File || kind == Connection || (kind == Listing && textMember(body, "scope") == "account");
}

bool redactPath(Value &value, std::string_view path, MemberDisposition disposition, std::string_view classification)
{
    const auto dot = path.find('.');
    const auto name = path.substr(0, dot);
    const auto rest = dot == path.npos ? std::string_view{} : path.substr(dot + 1);
    if (name == "*") {
        auto *array = std::get_if<Value::Array>(&value.data);
        return !array || std::ranges::all_of(*array, [&](Value &child) {
            return redactPath(child, rest, disposition, classification);
        });
    }
    auto *map = std::get_if<Value::Map>(&value.data);
    if (!map)
        return true;
    const auto child = std::ranges::find_if(*map, [&](const auto &entry) { return asText(entry.first) == name; });
    if (child == map->end() || omittedMember(child->second))
        return true;
    if (!rest.empty())
        return redactPath(child->second, rest, disposition, classification);
    if (disposition == MemberDisposition::Withhold)
        child->second = withholding(classification);
    if (disposition == MemberDisposition::Optional)
        map->erase(child);
    return disposition != MemberDisposition::Required;
}

}

bool redactSharing(RecordKind kind, Value &body, Carrier carrier, ValueProfile profile, SharePolicy policy)
{
    if (removeRecord(kind, body) || (kind == Link && privateDerived(body)))
        return false;
    const auto core = baseClass(recordName(kind), body);
    const auto selected = profileClass(kind, body, profile, core);
    const auto declared = textMember(body, "class");
    if (!policy.admits(core) || !policy.admits(selected) || (!declared.empty() && !policy.admits(declared)))
        return false;

    auto &map = std::get<Value::Map>(body.data);
    for (auto it = map.begin(); it != map.end();) {
        const auto field = asText(it->first);
        auto &value = it->second;
        if (omittedMember(value, opaqueMember(kind, field))) {
            ++it;
            continue;
        }
        // Core admission still applies when the application profile recognizes the kind.
        const auto coreMember = privacyMember(kind, body, field, core);
        const auto profileMember = privacyMember(kind, body, field, selected);
        if (!policy.admits(coreMember) || !policy.admits(profileMember)) {
            const auto denied = !policy.admits(coreMember) ? coreMember : profileMember;
            switch (memberDisposition(kind, carrier, field)) {
            case MemberDisposition::Withhold:
                value = withholding(denied);
                ++it;
                continue;
            case MemberDisposition::Optional:
                // Assertion provenance and immutable fields cannot be erased to admit the record.
                if (kind == Mark || kind == Evidence || kind == Annotation || kind == Link || kind == Ext)
                    return false;
                it = map.erase(it);
                continue;
            case MemberDisposition::Required:
                return false;
            }
        }
        bool admitted = true;
        privacyPaths(kind, body, field, [&](const MemberClass &entry, std::string_view path, bool claim) {
            if (!admitted || policy.admits(entry.category))
                return;
            if (kind == Evidence && field == "value") {
                const auto *nested = claim ? member(value, "value") : &value;
                if (nested)
                    checkPath(*nested, path, claim, [&] { admitted = false; });
            } else {
                admitted = redactPath(value, path, memberDisposition(kind, carrier, entry.path), entry.category);
            }
        });
        if (!admitted) {
            // Optional non-assertion containers without opt<T> (such as trace.added_at)
            // may be omitted when a required nested member is not admitted.
            if (kind != Mark && kind != Evidence && kind != Annotation && kind != Link && kind != Ext
                && memberDisposition(kind, carrier, field) == MemberDisposition::Optional) {
                it = map.erase(it);
                continue;
            }
            return false;
        }
        ++it;
    }
    return true;
}

void SharingRules::admit(std::string_view classification) const
{
    requireRule(classification != "private", "PRIV-SHARING-PRIVATE-MEMBER");
    requireRule(policy.admits(classification), "PRIV-SHARING-UNDECLARED");
}

void SharingRules::check(RecordKind kind, const Value &body, ValueProfile profile) const
{
    if (!sharing)
        return;
    requireRule(!removeRecord(kind, body), "PRIV-SHARING-RECORD-KIND");
    requireRule(kind != Link || !privateDerived(body), "PRIV-SHARING-PRIVATE-DERIVED");
    const auto core = baseClass(recordName(kind), body);
    const auto selected = profileClass(kind, body, profile, core);
    const auto declared = textMember(body, "class");
    if (declared == "private" || core == "private" || selected == "private")
        admit("private");
    admit(core);
    admit(selected);
    if (declared == "personal")
        admit(declared);

    for (const auto &[key, value] : std::get<Value::Map>(body.data)) {
        const auto field = asText(key);
        if (omittedMember(value, opaqueMember(kind, field)))
            continue;
        admit(privacyMember(kind, body, field, selected));
        privacyPaths(kind, body, field, [&](const MemberClass &entry, std::string_view path, bool claim) {
            const auto *nested = claim ? member(value, "value") : &value;
            if (nested)
                checkPath(*nested, path, claim, [&] { admit(entry.category); });
        });
    }
}

}
