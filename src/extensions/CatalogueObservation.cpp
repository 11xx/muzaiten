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
Value value(const std::string &input) { return {input}; }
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

template<typename CreditArtistId, typename ContributorArtistId>
Value metadata(const Fields &fields, RecordKind subjectRecordKind,
               CreditArtistId creditArtistId, ContributorArtistId contributorArtistId)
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
    if (subjectRecordKind != RecordKind::Recording)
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
        Value::Array result;
        result.reserve(static_cast<std::size_t>(entries.size()));
        for (qsizetype i = 0; i < entries.size(); ++i) {
            const auto &credit = entries[i];
            auto entry = object();
            setMember(entry, "artist", stringValue(creditArtistId(i, credit)));
            setMember(entry, "name", value(credit.name));
            putOptional(entry, "join", credit.join);
            result.push_back(std::move(entry));
        }
        return Value{std::move(result)};
    });
    putFact(body, "contributors", fields.contributors, [&](const auto &entries) {
        return array(entries, [&](const Contributor &contributor) {
            auto entry = object();
            if (contributor.artist) {
                if (const auto id = contributorArtistId(*contributor.artist); !id.empty())
                    setMember(entry, "artist", stringValue(id));
            }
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
    if (item.listing) {
        putFact(listing, "form", item.listing->form);
        putFact(listing, "quality", item.listing->quality);
    }
    return listing;
}

Value privateAttribution(const Item &item)
{
    auto body = object();
    setMember(body, "scope", stringValue("private"));
    putFact(body, "label", item.supplier);
    return body;
}

Value publicAttribution(const Reference &subjectRef, std::optional<std::string_view> listingId)
{
    auto body = object();
    setMember(body, "scope", stringValue("public"));
    const std::string key = subjectRef.service + "/" + subjectRef.item + ":" + subjectRef.key;
    setMember(body, "key", stringValue(key));
    if (listingId && !listingId->empty()) setMember(body, "ref", stringValue(*listingId));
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

bool isCompatiblePublicIdentifier(std::string_view canonical, std::string_view subjectKind)
{
    if (const auto stdSubject = identifierSubjectKind(canonical); !stdSubject.empty())
        return stdSubject == subjectKind;
    if (const auto registered = matchRegisteredServiceIdentifier(canonical))
        return registered->subject == subjectKind;
    return false;
}

bool isCompatibleRegistrySubject(SubjectKind kind, std::string_view subject)
{
    switch (kind) {
    case SubjectKind::Track:
    case SubjectKind::Recording:
        return subject == "listing" || subject == "recording" || subject == "track";
    case SubjectKind::Release:
        return subject == "release";
    case SubjectKind::ReleaseGroup:
        return subject == "release_group";
    case SubjectKind::Artist:
        return subject == "artist";
    case SubjectKind::Work:
        return subject == "work";
    case SubjectKind::Playlist:
    case SubjectKind::Genre:
    case SubjectKind::Link:
        return false;
    }
    return false;
}

} // namespace

bool isPublicCatalogueSubject(const QStringList &declaredServices, const Item &item)
{
    if (item.isBatchWrapper() || item.source.reportedScope != ReportedScope::Public)
        return false;
    if (!declaredServices.contains(QString::fromStdString(item.source.ref.service)))
        return false;
    const auto &service = item.source.ref.service;
    const auto &itemKind = item.source.ref.item;
    const auto &key = item.source.ref.key;
    const auto profile = registeredServiceItem(service, itemKind);
    if (!profile || !isCompatibleRegistrySubject(item.kind, profile->subject))
        return false;
    return matchesRegisteredServiceKey(service, itemKind, key);
}

bool isPublicCatalogueArtist(const QStringList &declaredServices, const Source &artist)
{
    if (artist.reportedScope != ReportedScope::Public)
        return false;
    if (!declaredServices.contains(QString::fromStdString(artist.ref.service)))
        return false;
    const auto &service = artist.ref.service;
    const auto &itemKind = artist.ref.item;
    const auto &key = artist.ref.key;
    const auto profile = registeredServiceItem(service, itemKind);
    if (!profile || profile->subject != "artist")
        return false;
    return matchesRegisteredServiceKey(service, itemKind, key);
}

bool isPublicCatalogueListing(const QStringList &declaredServices, const Item &item)
{
    if (!item.isTrackLike() || item.isBatchWrapper() || !item.listing)
        return false;
    if (!isPublicCatalogueSubject(declaredServices, item))
        return false;
    const auto &listing = *item.listing;
    if (listing.source.reportedScope != ReportedScope::Public)
        return false;
    if (!declaredServices.contains(QString::fromStdString(listing.source.ref.service)))
        return false;
    if (!isRegisteredService(listing.source.ref.service))
        return false;
    // Directly registered playable tuple stated on the listing matching the subject reference.
    if (listing.source.ref == item.source.ref)
        return true;
    // Shared-key-space listing must explicitly state its owning-service listing identifier.
    if (listing.source.ref.key != item.source.ref.key)
        return false;
    const std::string expectedRaw = item.source.ref.service + "/"
        + item.source.ref.item + ":" + item.source.ref.key;
    const auto expectedCanonical = normalizeIdentifier(expectedRaw, false);
    if (!expectedCanonical)
        return false;
    for (const auto &raw : listing.identifiers) {
        const auto canonical = normalizeIdentifier(raw.toStdString(), false);
        if (!canonical || *canonical != *expectedCanonical) continue;
        if (const auto registered = matchRegisteredServiceIdentifier(*canonical);
            registered && registered->subject == "listing") {
            return true;
        }
    }
    return false;
}

PreparedObservation::PreparedObservation(Spec spec)
    : scope(spec.subjectScope),
      listingEffectiveScope(spec.listingRef ? std::optional<ObservationScope>(spec.listingScope.value_or(spec.subjectScope)) : std::nullopt),
      emitListingOf(spec.emitListingOf && spec.listingRef.has_value()),
      legacyMediaReuse(spec.allowLegacyMediaReuse && spec.subjectScope == ObservationScope::Account
                       && spec.subjectRecordKind == RecordKind::Recording),
      declaredServices(std::move(spec.declaredServices)),
      ownerExtension(std::move(spec.extension)),
      ownerAccount(std::move(spec.account)),
      item(std::move(spec.item)),
      listingRef(std::move(spec.listingRef)),
      listingIdentifiers(std::move(spec.listingIdentifiers))
{
    if (scope == ObservationScope::Public) {
        required.append(ObservationIdentity::publicCoordinate(spec.subjectRef, spec.subjectRecordKind));
    } else {
        required.append(ObservationIdentity::accountCoordinate(ownerExtension, ownerAccount, spec.subjectRef, spec.subjectRecordKind));
    }
    if (listingRef) {
        listingIdentityIndex = required.size();
        if (*listingEffectiveScope == ObservationScope::Public) {
            required.append(ObservationIdentity::publicCoordinate(*listingRef, RecordKind::Listing));
        } else {
            required.append(ObservationIdentity::accountCoordinate(ownerExtension, ownerAccount, *listingRef, RecordKind::Listing));
        }
    }
    collectCreditAndContributorIdentities();
}

std::optional<ObservationIdentity> PreparedObservation::artistIdentity(const Source &artist) const
{
    if (artist.ref.service.empty() || artist.ref.item.empty() || artist.ref.key.empty())
        return std::nullopt;
    if (scope == ObservationScope::Public) {
        if (!isPublicCatalogueArtist(declaredServices, artist))
            return std::nullopt;
        return ObservationIdentity::publicCoordinate(artist.ref, RecordKind::Artist);
    }
    if (ownerExtension.isEmpty() || ownerAccount.isEmpty()) return std::nullopt;
    return ObservationIdentity::accountCoordinate(ownerExtension, ownerAccount, artist.ref, RecordKind::Artist);
}

void PreparedObservation::collectCreditAndContributorIdentities()
{
    QSet<ObservationIdentity> seen(required.begin(), required.end());
    const auto addArtist = [&](const ObservationIdentity &key) {
        if (seen.contains(key)) return;
        seen.insert(key);
        required.append(key);
    };
    if (const auto *credits = std::get_if<QVector<Credit>>(&item.fields.credits)) {
        for (qsizetype i = 0; i < credits->size(); ++i) {
            const auto &credit = (*credits)[i];
            if (credit.artist) {
                if (const auto key = artistIdentity(*credit.artist)) {
                    addArtist(*key);
                    continue;
                }
            }
            localCredits.append(LocalCreditSlot{i, credit.name});
        }
    }
    if (const auto *contributors = std::get_if<QVector<Contributor>>(&item.fields.contributors)) {
        for (const auto &contributor : *contributors) {
            if (!contributor.artist) continue;
            if (const auto key = artistIdentity(*contributor.artist))
                addArtist(*key);
        }
    }
}

std::vector<PreparedObservation::DesiredIdentifiedBy> PreparedObservation::desiredIdentifiedBy() const
{
    std::vector<DesiredIdentifiedBy> links;
    if (scope != ObservationScope::Public) return links;
    std::set<std::pair<qsizetype, std::string>> seen;
    if (listingIdentityIndex && listingEffectiveScope == ObservationScope::Public) {
        const auto &listing = required[*listingIdentityIndex];
        for (const auto &raw : listingIdentifiers) {
            const auto canonical = normalizeIdentifier(raw.toStdString(), false);
            if (!canonical) continue;
            if (!isCompatiblePublicIdentifier(*canonical, "listing")) continue;
            if (seen.emplace(*listingIdentityIndex, *canonical).second)
                links.push_back(DesiredIdentifiedBy{listing, *canonical});
        }
    }
    if (const auto *identifiers = std::get_if<QVector<QString>>(&item.fields.identifiers)) {
        const auto &subject = subjectIdentity();
        const auto subjectKind = recordName(subject.recordKind);
        for (const auto &raw : *identifiers) {
            const auto canonical = normalizeIdentifier(raw.toStdString(), false);
            if (!canonical) continue;
            if (!isCompatiblePublicIdentifier(*canonical, subjectKind)) continue;
            if (seen.emplace(0, *canonical).second)
                links.push_back(DesiredIdentifiedBy{subject, *canonical});
        }
    }
    for (qsizetype i = 1; i < required.size(); ++i) {
        const auto &identity = required[i];
        if (identity.scope != ObservationScope::Public || identity.recordKind != RecordKind::Artist)
            continue;
        const std::string raw = identity.ref.service + "/" + identity.ref.item + ":" + identity.ref.key;
        const auto canonical = normalizeIdentifier(raw, false);
        if (!canonical || !isCompatiblePublicIdentifier(*canonical, "artist")) continue;
        if (seen.emplace(i, *canonical).second)
            links.push_back(DesiredIdentifiedBy{identity, *canonical});
    }
    return links;
}

Bytes PreparedObservation::encodeAct() const
{
    QHash<ObservationIdentity, std::string> ordinals;
    Value::Array keys;
    keys.reserve(static_cast<std::size_t>(required.size()));
    for (const auto &key : required) {
        ordinals.insert(key, std::to_string(keys.size()));
        Value::Array parts;
        parts.push_back(Value{static_cast<std::uint64_t>(key.scope)});
        parts.push_back(value(key.extension));
        parts.push_back(value(key.account));
        parts.push_back(value(key.ref.service));
        parts.push_back(value(key.ref.item));
        parts.push_back(value(key.ref.key));
        parts.push_back(stringValue(recordName(key.recordKind)));
        keys.push_back(Value{std::move(parts)});
    }
    Value::Array localSlots;
    localSlots.reserve(static_cast<std::size_t>(localCredits.size()));
    for (const auto &slot : localCredits) {
        Value::Array entry;
        entry.push_back(Value{static_cast<std::uint64_t>(slot.slotIndex)});
        entry.push_back(value(slot.name));
        localSlots.push_back(Value{std::move(entry)});
    }
    auto act = object();
    setMember(act, "scope", Value{static_cast<std::uint64_t>(scope)});
    setMember(act, "emit_listing_of", Value{emitListingOf});
    setMember(act, "keys", Value{std::move(keys)});
    if (!localSlots.empty()) setMember(act, "local_credits", Value{std::move(localSlots)});
    if (hasListing() && listingRef && listingEffectiveScope) {
        setMember(act, "listing_scope", Value{static_cast<std::uint64_t>(*listingEffectiveScope)});
        auto lref = object();
        setMember(lref, "service", value(listingRef->service));
        setMember(lref, "item", value(listingRef->item));
        setMember(lref, "key", value(listingRef->key));
        setMember(act, "listing_ref", std::move(lref));
        if (!listingIdentifiers.isEmpty()) setMember(act, "listing_identifiers", value(listingIdentifiers));
        setMember(act, "listing", listingDetails(item));
    }
    if (scope == ObservationScope::Public) {
        setMember(act, "attribution", publicAttribution(subjectIdentity().ref, std::nullopt));
        putFact(act, "supplier", item.supplier);
    } else {
        setMember(act, "attribution", privateAttribution(item));
    }
    setMember(act, "fields", metadata(
        item.fields,
        subjectIdentity().recordKind,
        [&](qsizetype slotIndex, const Credit &credit) -> std::string {
            if (credit.artist) {
                if (const auto key = artistIdentity(*credit.artist))
                    return "id:" + *ordinals.constFind(*key);
            }
            return "local:" + std::to_string(slotIndex);
        },
        [&](const Source &artist) -> std::string {
            if (const auto key = artistIdentity(artist))
                return "id:" + *ordinals.constFind(*key);
            return {};
        }));
    return encodeRecord(act);
}

std::expected<AdmitCatalogue, ObservationError>
PreparedObservation::materialize(const ObservationAssignments &assignments, const ObservationFact &fact) const
{
    if (!validId(fact.origin, "origin") || !validId(fact.evidence, "evidence"))
        return std::unexpected(ObservationError{ObservationError::InvalidFact});
    if (scope != ObservationScope::Public && listingEffectiveScope == ObservationScope::Public)
        return std::unexpected(ObservationError{ObservationError::InvalidFact});
    std::set<std::string_view> used;
    for (qsizetype i = 0; i < required.size(); ++i) {
        if (fact.omitListing && listingIdentityIndex && i == *listingIdentityIndex) continue;
        const auto &identity = required[i];
        const auto id = assignments.constFind(identity);
        if (id == assignments.cend())
            return std::unexpected(ObservationError{ObservationError::MissingAssignment, identity});
        if (!validId(*id, recordName(identity.recordKind)))
            return std::unexpected(ObservationError{ObservationError::InvalidAssignment, identity});
        if (!used.insert(*id).second)
            return std::unexpected(ObservationError{ObservationError::ConflictingAssignment, identity});
    }
    for (const auto &slot : localCredits) {
        const auto it = fact.localCreditArtists.constFind(slot.slotIndex);
        if (it == fact.localCreditArtists.cend())
            return std::unexpected(ObservationError{ObservationError::MissingAssignment});
        if (!validId(*it, "artist"))
            return std::unexpected(ObservationError{ObservationError::InvalidAssignment});
        if (!used.insert(*it).second)
            return std::unexpected(ObservationError{ObservationError::ConflictingAssignment});
    }
    if (fact.listingOfLink) {
        if (fact.omitListing || !emitsListingOf() || !validId(fact.listingOfLink->id, "link") || !used.insert(fact.listingOfLink->id).second)
            return std::unexpected(ObservationError{ObservationError::InvalidFact});
        for (const auto &parent : fact.listingOfLink->supersedes) {
            if (!validId(parent, "link"))
                return std::unexpected(ObservationError{ObservationError::InvalidFact});
        }
    }
    if (!fact.identifiedByLinks.empty() && scope != ObservationScope::Public)
        return std::unexpected(ObservationError{ObservationError::InvalidFact});
    for (const auto &link : fact.identifiedByLinks) {
        if (!validId(link.linkId, "link") || !used.insert(link.linkId).second)
            return std::unexpected(ObservationError{ObservationError::InvalidFact});
    }

    const auto resolved = [&](const ObservationIdentity &identity) -> const std::string & {
        return *assignments.constFind(identity);
    };

    AdmitCatalogue batch;
    batch.origin = fact.origin;
    batch.records.reserve(static_cast<std::size_t>(required.size() + localCredits.size()) + 2 + fact.identifiedByLinks.size());
    const auto add = [&](RecordKind kind, const Value &body) {
        checkRecordShape(kind, body, batch.carrier, batch.profile);
        checkSemanticRecord(kind, body);
        batch.records.push_back({kind, encodeRecord(body)});
    };
    const auto makeAt = [&]() {
        return fact.at >= 0
            ? Value{std::uint64_t(fact.at)}
            : Value{Negative{std::uint64_t(-(fact.at + 1))}};
    };

    try {
        const auto &subject = subjectIdentity();
        const auto &subjectId = resolved(subject);
        std::optional<std::string_view> listingIdOpt;
        if (!fact.omitListing) {
            if (const auto listingKey = listingIdentity())
                listingIdOpt = resolved(*listingKey);
        }

        for (const auto &identity : required)
            if (identity.recordKind != RecordKind::Listing)
                add(identity.recordKind, anchor(resolved(identity)));

        for (const auto &slot : localCredits) {
            const auto &artistId = *fact.localCreditArtists.constFind(slot.slotIndex);
            auto body = anchor(artistId);
            if (!slot.name.isEmpty()) setMember(body, "name", value(slot.name));
            add(RecordKind::Artist, body);
        }

        if (listingIdOpt && listingRef && listingEffectiveScope && !fact.reuseExistingListing) {
            auto listing = listingDetails(item);
            setMember(listing, "id", stringValue(*listingIdOpt));
            setMember(listing, "service", value(listingRef->service));
            setMember(listing, "key", value(listingRef->key));
            if (*listingEffectiveScope == ObservationScope::Public) {
                setMember(listing, "scope", stringValue("public"));
            } else {
                setMember(listing, "scope", stringValue("account"));
                // Each segment is a checked token. The service and opaque key have their own members.
                const QStringList instance{ownerExtension, ownerAccount, QString::fromStdString(listingRef->item),
                                           QString::fromUtf8(recordName(subject.recordKind))};
                setMember(listing, "instance", value(instance.join(u'/')));
            }
            add(RecordKind::Listing, listing);
        }

        auto fieldsBody = metadata(
            item.fields,
            subject.recordKind,
            [&](qsizetype slotIndex, const Credit &credit) -> const std::string & {
                if (credit.artist) {
                    if (const auto key = artistIdentity(*credit.artist))
                        return resolved(*key);
                }
                return *fact.localCreditArtists.constFind(slotIndex);
            },
            [&](const Source &artist) -> std::string_view {
                if (const auto key = artistIdentity(artist))
                    return resolved(*key);
                return {};
            });

        auto evidence = anchor(fact.evidence);
        setMember(evidence, "subject", stringValue(subjectId));
        setMember(evidence, "method", stringValue("observed"));
        setMember(evidence, "at", makeAt());
        setMember(evidence, "origin", stringValue(fact.origin));
        if (scope == ObservationScope::Public) {
            auto observation = object();
            setMember(observation, "service", value(subject.ref.service));
            if (!subject.ref.item.empty()) setMember(observation, "item", value(subject.ref.item));
            setMember(observation, "key", value(subject.ref.key));
            putFact(observation, "supplier", item.supplier);
            setMember(observation, "fields", std::move(fieldsBody));

            const std::optional<std::string_view> publicListingRef =
                (listingIdOpt && listingEffectiveScope == ObservationScope::Public) ? listingIdOpt : std::nullopt;
            setMember(evidence, "kind", stringValue("catalogue-metadata/1"));
            setMember(evidence, "value", std::move(observation));
            setMember(evidence, "attribution", publicAttribution(subject.ref, publicListingRef));
        } else {
            auto source = object();
            if (listingIdOpt) {
                setMember(source, "listing", stringValue(*listingIdOpt));
            } else {
                const QString sourceKey = QStringList{ownerExtension, ownerAccount,
                    QString::fromStdString(subject.ref.service), QString::fromStdString(subject.ref.item),
                    QString::fromStdString(subject.ref.key)}.join(u'/');
                setMember(source, "key", value(sourceKey));
            }
            auto observation = object();
            setMember(observation, "source", std::move(source));
            setMember(observation, "fields", std::move(fieldsBody));

            setMember(evidence, "class", stringValue("private"));
            setMember(evidence, "kind", stringValue("private-metadata/1"));
            setMember(evidence, "value", std::move(observation));
            setMember(evidence, "attribution", privateAttribution(item));
        }
        add(RecordKind::Evidence, evidence);

        if (fact.listingOfLink && listingIdOpt) {
            auto link = anchor(fact.listingOfLink->id);
            setMember(link, "origin", stringValue(fact.origin));
            setMember(link, "from", stringValue(*listingIdOpt));
            setMember(link, "relation", stringValue("listing-of"));
            setMember(link, "to", stringValue(subjectId));
            setMember(link, "state", stringValue("accepted"));
            setMember(link, "rule", stringValue("org.muzaiten.extension-observation/1"));
            setMember(link, "at", makeAt());
            Value::Array supersedes;
            supersedes.reserve(fact.listingOfLink->supersedes.size());
            for (const auto &parent : fact.listingOfLink->supersedes)
                supersedes.push_back(stringValue(parent));
            setMember(link, "supersedes", Value{std::move(supersedes)});
            Value::Array cites;
            cites.push_back(stringValue(fact.evidence));
            setMember(link, "cites", Value{std::move(cites)});
            add(RecordKind::Link, link);
        }

        for (const auto &entry : fact.identifiedByLinks) {
            auto link = anchor(entry.linkId);
            setMember(link, "origin", stringValue(fact.origin));
            setMember(link, "from", stringValue(entry.from));
            setMember(link, "relation", stringValue("identified-by"));
            setMember(link, "to", stringValue(entry.key));
            setMember(link, "state", stringValue("candidate"));
            setMember(link, "rule", stringValue("org.muzaiten.extension-observation/1"));
            setMember(link, "at", makeAt());
            setMember(link, "supersedes", Value{Value::Array{}});
            Value::Array cites;
            cites.push_back(stringValue(fact.evidence));
            setMember(link, "cites", Value{std::move(cites)});
            add(RecordKind::Link, link);
        }
    } catch (const CodecError &) {
        return std::unexpected(ObservationError{ObservationError::InvalidRecord});
    }
    if (std::ranges::any_of(batch.records, [](const auto &record) { return record.body.size() > CatalogueBatch::maxRecordBytes; }))
        return std::unexpected(ObservationError{ObservationError::RecordTooLarge});
    return batch;
}

std::vector<muzaiten::domain::ObservationIdentity> PreparedObservation::domainRequiredIdentities() const
{
    std::vector<muzaiten::domain::ObservationIdentity> out;
    out.reserve(static_cast<std::size_t>(required.size()));
    for (const auto &id : required) out.push_back(static_cast<muzaiten::domain::ObservationIdentity>(id));
    return out;
}

muzaiten::domain::ObservationScope PreparedObservation::domainEffectiveScope() const
{
    return static_cast<muzaiten::domain::ObservationScope>(scope);
}

std::optional<muzaiten::domain::ObservationScope> PreparedObservation::domainListingScope() const
{
    if (!listingEffectiveScope) return std::nullopt;
    return static_cast<muzaiten::domain::ObservationScope>(*listingEffectiveScope);
}

muzaiten::domain::ObservationIdentity PreparedObservation::domainSubjectIdentity() const
{
    return static_cast<muzaiten::domain::ObservationIdentity>(subjectIdentity());
}

bool PreparedObservation::domainHasListing() const
{
    return hasListing();
}

std::optional<muzaiten::domain::ObservationIdentity> PreparedObservation::domainListingIdentity() const
{
    const auto id = listingIdentity();
    if (!id) return std::nullopt;
    return static_cast<muzaiten::domain::ObservationIdentity>(*id);
}

bool PreparedObservation::domainEmitsListingOf() const
{
    return emitsListingOf();
}

bool PreparedObservation::domainAllowsLegacyMediaReuse() const
{
    return allowsLegacyMediaReuse();
}

std::vector<muzaiten::domain::ObservationLocalCreditSlot> PreparedObservation::domainLocalCreditSlots() const
{
    std::vector<muzaiten::domain::ObservationLocalCreditSlot> out;
    out.reserve(static_cast<std::size_t>(localCredits.size()));
    for (const auto &slot : localCredits) {
        out.push_back({static_cast<std::size_t>(slot.slotIndex), slot.name.toStdString()});
    }
    return out;
}

std::vector<muzaiten::domain::ObservationDesiredIdentifiedBy> PreparedObservation::domainDesiredIdentifiedBy() const
{
    const auto desired = desiredIdentifiedBy();
    std::vector<muzaiten::domain::ObservationDesiredIdentifiedBy> out;
    out.reserve(desired.size());
    for (const auto &d : desired) {
        out.push_back({static_cast<muzaiten::domain::ObservationIdentity>(d.from), d.key});
    }
    return out;
}

muzaiten::musicdata::Bytes PreparedObservation::domainEncodeAct() const
{
    return encodeAct();
}

std::optional<muzaiten::domain::AdmitCatalogue> PreparedObservation::domainMaterialize(
    const muzaiten::domain::ObservationAssignments &assignments,
    const muzaiten::domain::ObservationFact &fact) const
{
    ObservationAssignments qtAssignments;
    for (const auto &[k, v] : assignments) {
        ObservationIdentity id;
        id.scope = static_cast<ObservationScope>(k.scope);
        id.extension = QString::fromStdString(k.extension);
        id.account = QString::fromStdString(k.account);
        id.ref.service = k.service;
        id.ref.item = k.item;
        id.ref.key = k.key;
        id.recordKind = k.recordKind;
        qtAssignments.insert(std::move(id), v);
    }
    ObservationFact qtFact;
    qtFact.evidence = fact.evidence;
    qtFact.origin = fact.origin;
    qtFact.at = fact.at;
    for (const auto &[idx, artistId] : fact.localCreditArtists) {
        qtFact.localCreditArtists.insert(static_cast<qsizetype>(idx), artistId);
    }
    if (fact.listingOfLink) {
        qtFact.listingOfLink = ObservationLinkAssignment{fact.listingOfLink->id, fact.listingOfLink->supersedes};
    }
    qtFact.identifiedByLinks.reserve(fact.identifiedByLinks.size());
    for (const auto &link : fact.identifiedByLinks) {
        qtFact.identifiedByLinks.push_back(ObservationIdentifiedByAssignment{link.from, link.key, link.linkId});
    }
    qtFact.reuseExistingListing = fact.reuseExistingListing;
    qtFact.omitListing = fact.omitListing;
    auto res = materialize(qtAssignments, qtFact);
    if (!res) return std::nullopt;
    return std::move(*res);
}
}
