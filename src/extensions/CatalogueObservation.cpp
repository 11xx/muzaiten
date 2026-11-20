#include "extensions/CatalogueObservation.h"

#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QSet>
#include <algorithm>
#include <set>

using namespace Qt::StringLiterals;

namespace ExtensionCatalogue {
using namespace muzaiten::musicdata;
using namespace muzaiten::domain;

namespace {

Value value(const QString &input) { return {input.toStdString()}; }
Value value(quint64 input) { return {std::uint64_t(input)}; }
Value value(bool input) { return {input}; }

Value value(PrivacyClass classification)
{
    switch (classification) {
    case PrivacyClass::Public: return withholding("public");
    case PrivacyClass::Personal: return withholding("personal");
    case PrivacyClass::Private: return withholding("private");
    case PrivacyClass::Unclassified: return withholding("unclassified");
    }
    Q_UNREACHABLE();
}

template<typename T, typename Convert>
void putFact(Value &body, std::string_view name, const Fact<T> &fact, Convert convert)
{
    if (const auto *item = std::get_if<T>(&fact)) setMember(body, name, convert(*item));
    else if (const auto *marker = std::get_if<PrivacyClass>(&fact)) setMember(body, name, value(*marker));
    else if (std::holds_alternative<Null>(fact)) setMember(body, name, Value{});
}

template<typename T>
void putOptional(Value &body, std::string_view name, const std::optional<T> &input)
{
    if (input) setMember(body, name, value(*input));
}

template<typename T, typename Convert>
Value array(const QVector<T> &input, Convert convert)
{
    Value::Array items;
    items.reserve(static_cast<std::size_t>(input.size()));
    for (const auto &entry : input) items.push_back(convert(entry));
    return {std::move(items)};
}

Value value(const ReplayGain &gain)
{
    auto body = object();
    setMember(body, "gain_db", value(gain.gainDb));
    setMember(body, "peak", value(gain.peak));
    return body;
}

Value value(const Alternate &alternate)
{
    auto body = object();
    setMember(body, "text", value(alternate.text));
    constexpr std::string_view kinds[]{"alias", "sort", "transliteration"};
    setMember(body, "kind", stringValue(kinds[static_cast<unsigned>(alternate.kind)]));
    putOptional(body, "locale", alternate.locale);
    putOptional(body, "script", alternate.script);
    return body;
}

Value value(const Rendition &quality)
{
    auto body = object();
    putOptional(body, "codec", quality.codec);
    putOptional(body, "bit_depth", quality.bitDepth);
    putOptional(body, "sample_rate_hz", quality.sampleRateHz);
    putOptional(body, "channels", quality.channels);
    putOptional(body, "bitrate_kbps", quality.bitrateKbps);
    return body;
}

Value value(const Role &role)
{
    auto body = object();
    putOptional(body, "role", role.role);
    putOptional(body, "text", role.text);
    return body;
}

template<typename T>
Value value(const QVector<T> &entries)
{
    return array(entries, [](const T &entry) { return value(entry); });
}

template<typename T>
void putFact(Value &body, std::string_view name, const Fact<T> &fact)
{
    putFact(body, name, fact, [](const T &input) { return value(input); });
}

template<typename ArtistId>
Value metadata(const Fields &fields, ArtistId artistId)
{
    auto body = object();
    putFact(body, "name", fields.name);
    putFact(body, "title", fields.title);
    putFact(body, "released", fields.released);
    putFact(body, "original_released", fields.originalReleased);
    putFact(body, "version", fields.version);
    putFact(body, "copyright", fields.copyright);
    putFact(body, "country", fields.country);
    putFact(body, "language", fields.language);
    putFact(body, "script", fields.script);
    putFact(body, "medium_format", fields.mediumFormat);
    putFact(body, "duration_ms", fields.durationMs);
    putFact(body, "explicit", fields.explicitContent);
    putFact(body, "labels", fields.labels);
    putFact(body, "genres", fields.genres);
    putFact(body, "identifiers", fields.identifiers);
    putFact(body, "catalogue_numbers", fields.catalogueNumbers);
    putFact(body, "release_types", fields.releaseTypes);
    putFact(body, "replaygain", fields.replayGain);
    putFact(body, "alternates", fields.alternates);
    putFact(body, "credits", fields.credits, [&](const auto &entries) {
        return array(entries, [&](const Credit &credit) {
            auto entry = object();
            setMember(entry, "artist", stringValue(artistId(credit.artist)));
            setMember(entry, "name", value(credit.name));
            putOptional(entry, "join", credit.join);
            return entry;
        });
    });
    putFact(body, "contributors", fields.contributors, [&](const auto &entries) {
        return array(entries, [&](const Contributor &contributor) {
            auto entry = object();
            if (contributor.artist) setMember(entry, "artist", stringValue(artistId(*contributor.artist)));
            setMember(entry, "name", value(contributor.name));
            setMember(entry, "roles", value(contributor.roles));
            return entry;
        });
    });
    return body;
}

Value listingDetails(const Item &item)
{
    auto listing = object();
    putFact(listing, "form", item.form);
    putFact(listing, "quality", item.quality);
    return listing;
}

Value attribution(const Item &item)
{
    auto body = object();
    setMember(body, "scope", stringValue("private"));
    putFact(body, "label", item.supplier);
    return body;
}

Value anchor(std::string_view id)
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    return body;
}

bool validId(std::string_view id, std::string_view kind)
{
    if (id.size() != kind.size() + 27) return false;
    try {
        return TypeId::parse(id).prefix == kind;
    } catch (const CodecError &) {
        return false;
    }
}

} // namespace

PreparedObservation::PreparedObservation(const Session &session, const Item &selected, RecordKind kind)
    : item(selected), required{{session.extension, session.connection.id, item.source.ref, item.kind, kind},
                               {session.extension, session.connection.id, item.source.ref, item.kind, RecordKind::Listing}}
{
    QSet<ObservationIdentity> seen(required.begin(), required.end());
    const auto addArtist = [&](const Source &source) {
        auto key = artistIdentity(source);
        if (seen.contains(key)) return;
        seen.insert(key);
        required.append(std::move(key));
    };
    if (const auto *credits = std::get_if<QVector<Credit>>(&item.fields.credits))
        for (const auto &credit : *credits) addArtist(credit.artist);
    if (const auto *contributors = std::get_if<QVector<Contributor>>(&item.fields.contributors))
        for (const auto &contributor : *contributors)
            if (contributor.artist) addArtist(*contributor.artist);
}

ObservationIdentity PreparedObservation::artistIdentity(const Source &artist) const
{
    return {required.front().extension, required.front().account, artist.ref, SubjectKind::Artist, RecordKind::Artist};
}

Bytes PreparedObservation::encodeAct() const
{
    QHash<ObservationIdentity, std::string> ordinals;
    Value::Array keys;
    keys.reserve(static_cast<std::size_t>(required.size()));
    for (const auto &key : required) {
        ordinals.insert(key, std::to_string(keys.size()));
        Value::Array parts;
        for (const auto *text : {&key.extension, &key.account, &key.ref.service, &key.ref.item, &key.ref.key})
            parts.push_back(value(*text));
        parts.push_back(Value{std::uint64_t(key.subjectKind)});
        parts.push_back(stringValue(recordName(key.recordKind)));
        keys.push_back(Value{std::move(parts)});
    }
    auto act = object();
    setMember(act, "keys", Value{std::move(keys)});
    setMember(act, "listing", listingDetails(item));
    setMember(act, "attribution", attribution(item));
    setMember(act, "fields", metadata(item.fields, [&](const Source &artist) {
        return *ordinals.constFind(artistIdentity(artist));
    }));
    return encodeRecord(act);
}

std::expected<AdmitCatalogue, ObservationError>
PreparedObservation::materialize(const ObservationAssignments &assignments, const ObservationFact &fact) const
{
    if (!validId(fact.origin, "origin") || !validId(fact.evidence, "evidence"))
        return std::unexpected(ObservationError{ObservationError::InvalidFact});
    std::set<std::string_view> used;
    for (const auto &identity : required) {
        const auto id = assignments.constFind(identity);
        if (id == assignments.cend())
            return std::unexpected(ObservationError{ObservationError::MissingAssignment, identity});
        if (!validId(*id, recordName(identity.recordKind)))
            return std::unexpected(ObservationError{ObservationError::InvalidAssignment, identity});
        if (!used.insert(*id).second)
            return std::unexpected(ObservationError{ObservationError::ConflictingAssignment, identity});
    }
    const auto resolved = [&](const ObservationIdentity &identity) -> const std::string & {
        return *assignments.constFind(identity);
    };

    AdmitCatalogue batch;
    batch.origin = fact.origin;
    batch.records.reserve(static_cast<std::size_t>(required.size()) + 1);
    const auto add = [&](RecordKind kind, const Value &body) {
        checkRecordShape(kind, body, batch.carrier, batch.profile);
        checkSemanticRecord(kind, body);
        batch.records.push_back({kind, encodeRecord(body)});
    };
    try {
        const auto &subject = required[0];
        const auto &listingId = resolved(required[1]);
        for (const auto &identity : required)
            if (identity.recordKind != RecordKind::Listing)
                add(identity.recordKind, anchor(resolved(identity)));

        auto listing = listingDetails(item);
        setMember(listing, "id", stringValue(listingId));
        setMember(listing, "scope", stringValue("account"));
        setMember(listing, "service", value(subject.ref.service));
        setMember(listing, "key", value(subject.ref.key));
        // Each segment is a checked token. The service and opaque key have their own members.
        const QStringList instance{subject.extension, subject.account, subject.ref.item,
                                   QString::fromUtf8(recordName(subject.recordKind))};
        setMember(listing, "instance", value(instance.join(u'/')));
        add(RecordKind::Listing, listing);

        auto source = object();
        setMember(source, "listing", stringValue(listingId));
        auto observation = object();
        setMember(observation, "source", std::move(source));
        setMember(observation, "fields", metadata(item.fields, [&](const Source &artist) {
            return resolved(artistIdentity(artist));
        }));

        auto evidence = anchor(fact.evidence);
        setMember(evidence, "class", stringValue("private"));
        setMember(evidence, "subject", stringValue(resolved(subject)));
        setMember(evidence, "kind", stringValue("private-metadata/1"));
        setMember(evidence, "value", std::move(observation));
        setMember(evidence, "attribution", attribution(item));
        setMember(evidence, "method", stringValue("observed"));
        setMember(evidence, "at", fact.at >= 0 ? Value{std::uint64_t(fact.at)} : Value{Negative{std::uint64_t(-(fact.at + 1))}});
        setMember(evidence, "origin", stringValue(fact.origin));
        add(RecordKind::Evidence, evidence);
    } catch (const CodecError &) {
        return std::unexpected(ObservationError{ObservationError::InvalidRecord});
    }
    if (std::ranges::any_of(batch.records, [](const auto &record) { return record.body.size() > CatalogueBatch::maxRecordBytes; }))
        return std::unexpected(ObservationError{ObservationError::RecordTooLarge});
    return batch;
}
}
