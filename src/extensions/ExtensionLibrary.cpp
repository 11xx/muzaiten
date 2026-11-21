#include "extensions/ExtensionLibrary.h"

#include "core/MediaRef.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>

using namespace Qt::StringLiterals;

namespace ExtensionLibrary {
namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

bool hasUnsafeCharacters(const QString &text)
{
    for (QChar ch : text) {
        if (ch == QChar::Null || (ch.unicode() < 0x20 && ch != u'\t')) return true;
    }
    return false;
}

bool containsUrl(const QString &text)
{
    return text.contains(u"://"_s, Qt::CaseInsensitive);
}

bool validPlainText(const QString &text, qsizetype maxLen = 512, bool allowEmpty = true)
{
    if (text.isEmpty()) return allowEmpty;
    return text.size() <= maxLen && !hasUnsafeCharacters(text) && !containsUrl(text);
}

bool isSecretFieldName(const QString &name)
{
    const QString lower = name.toLower();
    return lower == u"url"_s || lower == u"uri"_s || lower == u"token"_s
        || lower == u"access_token"_s || lower == u"refresh_token"_s
        || lower == u"credentials"_s || lower == u"authorization"_s
        || lower == u"password"_s || lower == u"secret"_s
        || lower == u"lease"_s || lower == u"lease_id"_s;
}

bool validTypeId(const QString &text, std::string_view expectedPrefix)
{
    if (text.isEmpty() || text.size() > 128) return false;
    try {
        const auto parsed = TypeId::parse(text.toStdString());
        return parsed.prefix == expectedPrefix;
    } catch (const CodecError &) {
        return false;
    }
}

bool validHex64(const QString &text)
{
    if (text.size() != 64) return false;
    for (QChar ch : text) {
        const ushort u = ch.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
    }
    return true;
}

bool readNonNegativeInt(const QJsonValue &value, qint64 &out, qint64 maxVal = std::numeric_limits<qint64>::max())
{
    if (!value.isDouble()) return false;
    const double d = value.toDouble();
    if (!std::isfinite(d) || std::floor(d) != d || d < 0 || d > 9007199254740991.0) return false;
    const auto integer = static_cast<qint64>(d);
    if (integer > maxVal) return false;
    out = integer;
    return true;
}

std::expected<Value, QString> jsonToCbor(const QJsonValue &input, int depth = 0)
{
    if (depth > 8) return std::unexpected(u"invalid_library_request"_s);
    switch (input.type()) {
    case QJsonValue::Null:
    case QJsonValue::Undefined:
        return Value{};
    case QJsonValue::Bool:
        return Value{input.toBool()};
    case QJsonValue::Double: {
        const double d = input.toDouble();
        if (!std::isfinite(d)) return std::unexpected(u"invalid_library_request"_s);
        if (std::floor(d) == d && d >= -9007199254740991.0 && d <= 9007199254740991.0) {
            const auto i = static_cast<qint64>(d);
            if (i >= 0) return Value{static_cast<std::uint64_t>(i)};
            return Value{Negative{static_cast<std::uint64_t>(-(i + 1))}};
        }
        return stringValue(QString::number(d, 'g', 17).toStdString());
    }
    case QJsonValue::String: {
        const QString s = input.toString();
        if (!validPlainText(s, 2048, true)) return std::unexpected(u"invalid_library_request"_s);
        return stringValue(s.toStdString());
    }
    case QJsonValue::Array: {
        Value::Array array;
        const auto source = input.toArray();
        if (source.size() > 128) return std::unexpected(u"invalid_library_request"_s);
        array.reserve(static_cast<std::size_t>(source.size()));
        for (const auto &item : source) {
            auto converted = jsonToCbor(item, depth + 1);
            if (!converted) return std::unexpected(converted.error());
            array.push_back(std::move(*converted));
        }
        return Value{std::move(array)};
    }
    case QJsonValue::Object: {
        auto map = object();
        const auto obj = input.toObject();
        if (obj.size() > 64) return std::unexpected(u"invalid_library_request"_s);
        for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
            if (!validPlainText(it.key(), 128, false) || isSecretFieldName(it.key()))
                return std::unexpected(u"invalid_library_request"_s);
            auto converted = jsonToCbor(it.value(), depth + 1);
            if (!converted) return std::unexpected(converted.error());
            setMember(map, it.key().toStdString(), std::move(*converted));
        }
        return map;
    }
    }
    return std::unexpected(u"invalid_library_request"_s);
}

QString personalStateName(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return u"unobserved"_s;
    case PersonalState::Set: return u"set"_s;
    case PersonalState::Cleared: return u"cleared"_s;
    case PersonalState::Erased: return u"erased"_s;
    case PersonalState::Withheld: return u"withheld"_s;
    }
    return u"unobserved"_s;
}

QString coreText(const Value *body, std::string_view field)
{
    const auto view = text(member(body, field));
    return QString::fromUtf8(view.data(), static_cast<qsizetype>(view.size()));
}

QJsonObject occurrenceJsonFromCore(const CorePlaylistOccurrence &row,
                                   const QString &extensionId,
                                   const QString &connectionId,
                                   const CoreStore &core,
                                   bool &owned)
{
    owned = false;
    const Value &body = row.body;
    const Value *qFields = member(member(member(body, "extensions"), "org.muzaiten"), "queue");
    const QString id = coreText(&body, "id");
    const QString recording = coreText(&body, "recording");
    const QString boundTo = coreText(&body, "bound_to");
    const QString extField = coreText(qFields, "extension");
    const QString connField = coreText(qFields, "extension_connection");
    const QString mediaUri = coreText(qFields, "media_uri");
    const QString listingField = coreText(qFields, "extension_listing");
    const QString effectiveListing = !boundTo.isEmpty() && boundTo.startsWith(u"listing_"_s)
        ? boundTo : listingField;

    bool matchesExtension = false;
    QString itemId;
    if (!mediaUri.isEmpty()) {
        if (const auto ref = MediaRef::fromUri(mediaUri)) {
            if (ref->extensionId == extensionId) {
                matchesExtension = true;
                itemId = ref->item;
            } else {
                return {};
            }
        }
    }
    if (!matchesExtension && !extField.isEmpty()) {
        if (extField == extensionId) matchesExtension = true;
        else return {};
    }
    if (!matchesExtension && !effectiveListing.isEmpty()) {
        const auto owns = core.ownsListing(extensionId.toStdString(), connectionId.toStdString(),
                                           effectiveListing.toStdString());
        if (owns && *owns) matchesExtension = true;
    }
    if (!matchesExtension) return {};
    if (!connectionId.isEmpty() && !connField.isEmpty() && connField != connectionId) return {};
    owned = true;

    const Value *display = member(body, "display");
    QJsonObject entry{
        {u"occurrence"_s, id},
        {u"position"_s, static_cast<qint64>(row.place)},
        {u"title"_s, coreText(display, "title")},
        {u"artist"_s, coreText(display, "artist")},
        {u"album"_s, coreText(display, "album")},
    };
    if (const auto *duration = get<std::uint64_t>(member(display, "duration_ms")))
        entry.insert(u"duration_ms"_s, static_cast<qint64>(*duration));
    if (!recording.isEmpty()) entry.insert(u"recording"_s, recording);
    if (!effectiveListing.isEmpty()) entry.insert(u"listing"_s, effectiveListing);
    if (!itemId.isEmpty()) entry.insert(u"item"_s, itemId);
    const QString attribution = coreText(qFields, "source_attribution");
    if (!attribution.isEmpty()) entry.insert(u"source_attribution"_s, attribution);
    const QString artworkRef = coreText(qFields, "artwork_ref");
    if (!artworkRef.isEmpty()) {
        QJsonObject art{{u"ref"_s, artworkRef}};
        const QString sha = coreText(qFields, "artwork_sha256");
        if (!sha.isEmpty()) art.insert(u"sha256"_s, sha);
        if (const auto *w = get<std::uint64_t>(member(qFields, "artwork_width")); w && *w > 0)
            art.insert(u"width"_s, static_cast<qint64>(*w));
        if (const auto *h = get<std::uint64_t>(member(qFields, "artwork_height")); h && *h > 0)
            art.insert(u"height"_s, static_cast<qint64>(*h));
        entry.insert(u"artwork"_s, art);
    }
    return entry;
}

QJsonObject occurrenceJsonFromTrack(const Track &track, qsizetype position,
                                    const QString &extensionId, const QString &connectionId, bool &owned)
{
    owned = false;
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref || ref->extensionId != extensionId) return {};
    if (!connectionId.isEmpty() && !track.extensionConnectionId.isEmpty()
        && track.extensionConnectionId != connectionId)
        return {};
    owned = true;
    QJsonObject entry{
        {u"occurrence"_s, track.queueOccurrenceId},
        {u"position"_s, static_cast<qint64>(position)},
        {u"item"_s, ref->item},
        {u"title"_s, track.title},
        {u"artist"_s, track.artistName},
        {u"album"_s, track.albumTitle},
        {u"duration_ms"_s, track.durationMs},
    };
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty())
        entry.insert(u"recording"_s, track.localCatalogue->recording);
    if (!track.extensionListingId.isEmpty()) entry.insert(u"listing"_s, track.extensionListingId);
    if (!track.sourceAttribution.isEmpty()) entry.insert(u"source_attribution"_s, track.sourceAttribution);
    if (!track.extensionArtworkRef.isEmpty()) {
        QJsonObject art{{u"ref"_s, track.extensionArtworkRef}};
        if (!track.extensionArtworkSha256.isEmpty()) art.insert(u"sha256"_s, track.extensionArtworkSha256);
        if (track.extensionArtworkWidth > 0) art.insert(u"width"_s, track.extensionArtworkWidth);
        if (track.extensionArtworkHeight > 0) art.insert(u"height"_s, track.extensionArtworkHeight);
        entry.insert(u"artwork"_s, art);
    }
    return entry;
}

} // namespace

std::expected<ReadRequest, QString> parseReadRequest(const QJsonObject &params, bool allowFileLocators)
{
    static const QSet<QString> allowedKeys{
        u"connection"_s, u"generation"_s, u"query"_s, u"limit"_s, u"cursor"_s,
        u"listings"_s, u"listing"_s, u"subjects"_s, u"include_file_locators"_s,
    };
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!allowedKeys.contains(it.key()))
            return std::unexpected(u"invalid_library_request"_s);
    }
    ReadRequest req;
    const QString query = params.value(u"query"_s).toString();
    if (query == u"sources"_s) req.query = ReadRequest::Query::Sources;
    else if (query == u"personal"_s) req.query = ReadRequest::Query::Personal;
    else if (query == u"queue-occurrences"_s) req.query = ReadRequest::Query::QueueOccurrences;
    else return std::unexpected(u"invalid_library_request"_s);

    if (params.contains(u"limit"_s)) {
        qint64 limit = 0;
        if (!readNonNegativeInt(params.value(u"limit"_s), limit, maxPageLimit) || limit < 1)
            return std::unexpected(u"invalid_library_request"_s);
        req.limit = static_cast<int>(limit);
    }
    if (params.contains(u"cursor"_s) && !params.value(u"cursor"_s).isNull()) {
        if (!params.value(u"cursor"_s).isString())
            return std::unexpected(u"invalid_library_request"_s);
        req.cursor = params.value(u"cursor"_s).toString();
        if (req.cursor.isEmpty() || req.cursor.size() > 128 || hasUnsafeCharacters(req.cursor))
            return std::unexpected(u"stale_cursor"_s);
    }

    if (params.contains(u"include_file_locators"_s)) {
        if (req.query != ReadRequest::Query::Sources || !params.value(u"include_file_locators"_s).isBool())
            return std::unexpected(u"invalid_library_request"_s);
        req.includeFileLocators = params.value(u"include_file_locators"_s).toBool();
        if (req.includeFileLocators && !allowFileLocators)
            return std::unexpected(u"capability_denied"_s);
    }

    const auto parseIdList = [&](const QString &key, QStringList &target, std::string_view requiredPrefix) -> bool {
        if (!params.contains(key)) return true;
        const auto val = params.value(key);
        if (!val.isArray()) return false;
        const auto arr = val.toArray();
        if (arr.size() > maxPageLimit) return false;
        for (const auto &entry : arr) {
            if (!entry.isString()) return false;
            const QString id = entry.toString();
            if (id.isEmpty() || id.size() > 128 || hasUnsafeCharacters(id)) return false;
            if (!requiredPrefix.empty() && !validTypeId(id, requiredPrefix)) return false;
            target.append(id);
        }
        return true;
    };

    if (req.query == ReadRequest::Query::Sources) {
        if (params.contains(u"subjects"_s)) return std::unexpected(u"invalid_library_request"_s);
        if (params.contains(u"listing"_s)) {
            if (params.contains(u"listings"_s) || !params.value(u"listing"_s).isString())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = params.value(u"listing"_s).toString();
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList(u"listings"_s, req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
    } else if (req.query == ReadRequest::Query::Personal) {
        if (params.contains(u"listing"_s)) {
            if (params.contains(u"listings"_s) || !params.value(u"listing"_s).isString())
                return std::unexpected(u"invalid_library_request"_s);
            const QString id = params.value(u"listing"_s).toString();
            if (!validTypeId(id, "listing")) return std::unexpected(u"invalid_library_request"_s);
            req.listings.append(id);
        } else if (!parseIdList(u"listings"_s, req.listings, "listing")) {
            return std::unexpected(u"invalid_library_request"_s);
        }
        if (!parseIdList(u"subjects"_s, req.subjects, {}))
            return std::unexpected(u"invalid_library_request"_s);
        if (!req.listings.isEmpty() && !req.subjects.isEmpty())
            return std::unexpected(u"invalid_library_request"_s);
    } else {
        if (params.contains(u"listings"_s) || params.contains(u"listing"_s) || params.contains(u"subjects"_s))
            return std::unexpected(u"invalid_library_request"_s);
    }

    QJsonObject digestObj{
        {u"query"_s, query},
        {u"listings"_s, QJsonArray::fromStringList(req.listings)},
        {u"subjects"_s, QJsonArray::fromStringList(req.subjects)},
        {u"include_file_locators"_s, req.includeFileLocators},
    };
    req.queryDigest = QCryptographicHash::hash(QJsonDocument(digestObj).toJson(QJsonDocument::Compact),
                                               QCryptographicHash::Sha256);
    return req;
}

std::expected<ReadResponse, QString> executeRead(const CorePath &corePath,
                                                 const QString &extensionId,
                                                 const QString &connectionId,
                                                 const ReadRequest &request,
                                                 qsizetype offset,
                                                 bool allowFileLocators,
                                                 const QVector<Track> &liveQueueFallback)
{
    auto core = CoreStore::open(corePath);
    if (!core) return std::unexpected(u"storage_unavailable"_s);
    const auto install = core->installation();
    if (!install) return std::unexpected(u"storage_unavailable"_s);

    const std::string ext = extensionId.toStdString();
    const std::string conn = connectionId.toStdString();
    QVector<QJsonObject> allRows;

    if (request.query == ReadRequest::Query::Sources) {
        std::vector<std::string> listings;
        if (!request.listings.isEmpty()) {
            listings.reserve(static_cast<std::size_t>(request.listings.size()));
            for (const auto &listing : request.listings) {
                const auto owned = core->ownsListing(ext, conn, listing.toStdString());
                if (!owned) return std::unexpected(mapCoreError(owned.error()));
                if (!*owned) return std::unexpected(u"scope_denied"_s);
                listings.push_back(listing.toStdString());
            }
        } else {
            const auto owned = core->ownedListings(ext, conn);
            if (!owned) return std::unexpected(mapCoreError(owned.error()));
            listings = *owned;
        }
        std::sort(listings.begin(), listings.end());
        listings.erase(std::unique(listings.begin(), listings.end()), listings.end());

        for (const auto &listing : listings) {
            const auto resolved = core->listingResolvedSubjects(ext, conn, listing);
            if (!resolved) return std::unexpected(mapCoreError(resolved.error()));
            std::set<std::string> recordings;
            for (const auto &subject : *resolved) {
                if (prefix(subject) == "recording") recordings.insert(subject);
            }
            for (const auto &recording : recordings) {
                const auto sources = core->recordingSources(recording);
                if (!sources) return std::unexpected(mapCoreError(sources.error()));
                for (const auto &src : *sources) {
                    if (src.kind == RecordingSourceKind::Listing && src.privateSource) {
                        const auto ownsSrc = core->ownsListing(ext, conn, src.id);
                        if (!ownsSrc || !*ownsSrc) continue;
                    }
                    QJsonObject row{
                        {u"listing"_s, QString::fromStdString(listing)},
                        {u"recording"_s, QString::fromStdString(recording)},
                        {u"source"_s, QString::fromStdString(src.id)},
                        {u"kind"_s, src.kind == RecordingSourceKind::File ? u"file"_s : u"listing"_s},
                        {u"private"_s, src.privateSource},
                    };
                    QJsonArray targets;
                    for (const auto &binding : src.bindings) {
                        QJsonObject targetObj{{u"target"_s, QString::fromStdString(binding.target)}};
                        if (binding.release)
                            targetObj.insert(u"release"_s, QString::fromStdString(*binding.release));
                        targets.append(targetObj);
                    }
                    row.insert(u"bindings"_s, targets);
                    if (src.kind == RecordingSourceKind::File && allowFileLocators && request.includeFileLocators) {
                        const auto loc = core->fileLocator(src.id);
                        if (loc && *loc && !(*loc)->empty())
                            row.insert(u"locator"_s, QString::fromStdString(**loc));
                    }
                    allRows.append(std::move(row));
                }
            }
        }
    } else if (request.query == ReadRequest::Query::Personal) {
        std::vector<std::pair<std::string, std::string>> subjectPairs; // (listing, subject)
        if (!request.subjects.isEmpty()) {
            const auto owned = core->ownedListings(ext, conn);
            if (!owned) return std::unexpected(mapCoreError(owned.error()));
            std::map<std::string, std::string> allowedSubjects; // subject -> listing
            for (const auto &listing : *owned) {
                const auto resolved = core->listingResolvedSubjects(ext, conn, listing);
                if (!resolved) continue;
                for (const auto &subject : *resolved)
                    allowedSubjects.try_emplace(subject, listing);
            }
            for (const auto &requested : request.subjects) {
                const std::string key = requested.toStdString();
                const auto it = allowedSubjects.find(key);
                if (it == allowedSubjects.end())
                    return std::unexpected(u"scope_denied"_s);
                subjectPairs.emplace_back(it->second, key);
            }
        } else {
            std::vector<std::string> listings;
            if (!request.listings.isEmpty()) {
                for (const auto &listing : request.listings) {
                    const auto owned = core->ownsListing(ext, conn, listing.toStdString());
                    if (!owned) return std::unexpected(mapCoreError(owned.error()));
                    if (!*owned) return std::unexpected(u"scope_denied"_s);
                    listings.push_back(listing.toStdString());
                }
            } else {
                const auto owned = core->ownedListings(ext, conn);
                if (!owned) return std::unexpected(mapCoreError(owned.error()));
                listings = *owned;
            }
            std::set<std::pair<std::string, std::string>> seen;
            for (const auto &listing : listings) {
                const auto resolved = core->listingResolvedSubjects(ext, conn, listing);
                if (!resolved) return std::unexpected(mapCoreError(resolved.error()));
                for (const auto &subject : *resolved) {
                    if (seen.emplace(listing, subject).second)
                        subjectPairs.emplace_back(listing, subject);
                }
            }
        }

        // Batch personalViews calls within maxCoreViewPage chunks.
        for (std::size_t base = 0; base < subjectPairs.size(); base += maxCoreViewPage) {
            const std::size_t count = std::min(maxCoreViewPage, subjectPairs.size() - base);
            std::vector<std::string> batch;
            batch.reserve(count);
            for (std::size_t i = 0; i < count; ++i) batch.push_back(subjectPairs[base + i].second);
            const auto views = core->personalViews(install->listener, batch);
            if (!views) return std::unexpected(mapCoreError(views.error()));
            for (std::size_t i = 0; i < views->size(); ++i) {
                const auto &view = (*views)[i];
                QJsonObject ratingObj{{u"state"_s, personalStateName(view.active.state)}};
                if (view.active.score)
                    ratingObj.insert(u"score"_s, static_cast<int>(*view.active.score));
                QJsonObject prefObj{{u"state"_s, personalStateName(view.preference.state)}};
                if (view.preference.value) {
                    prefObj.insert(u"value"_s, *view.preference.value == Preference::Like
                        ? u"like"_s : u"dislike"_s);
                }
                allRows.append(QJsonObject{
                    {u"listing"_s, QString::fromStdString(subjectPairs[base + i].first)},
                    {u"subject"_s, QString::fromStdString(view.subject)},
                    {u"canonical_subject"_s, QString::fromStdString(view.ratings.canonicalSubject)},
                    {u"rating"_s, ratingObj},
                    {u"preference"_s, prefObj},
                });
            }
        }
    } else {
        const auto current = core->currentQueue();
        if (!current) return std::unexpected(mapCoreError(current.error()));
        if (*current) {
            for (const auto &occ : (*current)->occurrences) {
                bool owned = false;
                auto entry = occurrenceJsonFromCore(occ, extensionId, connectionId, *core, owned);
                if (owned) allRows.append(std::move(entry));
            }
        } else {
            for (qsizetype i = 0; i < liveQueueFallback.size(); ++i) {
                bool owned = false;
                auto entry = occurrenceJsonFromTrack(liveQueueFallback.at(i), i, extensionId, connectionId, owned);
                if (owned) allRows.append(std::move(entry));
            }
        }
    }

    ReadResponse response;
    response.revision = install->frontier;
    const qsizetype start = std::clamp<qsizetype>(offset, 0, allRows.size());
    const qsizetype end = std::min<qsizetype>(allRows.size(), start + request.limit);
    for (qsizetype i = start; i < end; ++i) response.items.append(allRows.at(i));
    response.hasMore = end < allRows.size();
    response.nextOffset = end;
    return response;
}

std::expected<ParsedCommand, QString> parseCommandRequest(const QString &extensionId,
                                                          const QString &connectionId,
                                                          const QJsonObject &params)
{
    static const QSet<QString> allowedTop{
        u"connection"_s, u"generation"_s, u"operation_id"_s, u"command"_s, u"expected_revision"_s, u"args"_s,
    };
    for (auto it = params.constBegin(); it != params.constEnd(); ++it) {
        if (!allowedTop.contains(it.key()))
            return std::unexpected(u"invalid_library_request"_s);
    }

    const QString operationId = params.value(u"operation_id"_s).toString();
    const QString commandName = params.value(u"command"_s).toString();
    if (operationId.isEmpty() || operationId.size() > 80 || hasUnsafeCharacters(operationId))
        return std::unexpected(u"invalid_library_request"_s);
    qint64 expectedRev = -1;
    if (!params.contains(u"expected_revision"_s) || !readNonNegativeInt(params.value(u"expected_revision"_s), expectedRev))
        return std::unexpected(u"invalid_library_request"_s);
    if (!params.value(u"args"_s).isObject())
        return std::unexpected(u"invalid_library_request"_s);
    const QJsonObject args = params.value(u"args"_s).toObject();

    const std::string clientId = "ext:" + extensionId.toStdString() + ":" + operationId.toStdString();
    if (clientId.size() > 128)
        return std::unexpected(u"invalid_library_request"_s);

    ParsedCommand parsed;
    parsed.operationId = operationId;
    parsed.commandName = commandName;
    parsed.coreCommand.id = clientId;
    parsed.coreCommand.expectedFrontier = static_cast<std::uint64_t>(expectedRev);

    if (commandName == u"enqueue"_s) {
        static const QSet<QString> allowedArgs{u"items"_s, u"play_next"_s};
        for (auto it = args.constBegin(); it != args.constEnd(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);
        if (args.contains(u"play_next"_s) && !args.value(u"play_next"_s).isBool())
            return std::unexpected(u"invalid_library_request"_s);
        parsed.playNext = args.value(u"play_next"_s).toBool(false);
        if (!args.value(u"items"_s).isArray())
            return std::unexpected(u"invalid_library_request"_s);
        const auto items = args.value(u"items"_s).toArray();
        if (items.isEmpty() || items.size() > maxEnqueueItems)
            return std::unexpected(u"invalid_library_request"_s);

        static const QSet<QString> allowedItemKeys{
            u"item"_s, u"listing"_s, u"recording"_s, u"title"_s, u"artist"_s, u"album_artist"_s,
            u"album"_s, u"date"_s, u"codec"_s, u"duration_ms"_s, u"track_number"_s, u"disc_number"_s,
            u"sample_rate_hz"_s, u"bit_depth"_s, u"channels"_s, u"artwork"_s, u"source_attribution"_s,
        };
        AppendQueueOccurrences cmd;
        cmd.extension = extensionId.toStdString();
        cmd.connection = connectionId.toStdString();
        cmd.playNext = parsed.playNext;
        cmd.occurrences.reserve(static_cast<std::size_t>(items.size()));
        parsed.enqueueTracks.reserve(items.size());

        for (const auto &entryVal : items) {
            if (!entryVal.isObject()) return std::unexpected(u"invalid_library_request"_s);
            const auto obj = entryVal.toObject();
            for (auto it = obj.constBegin(); it != obj.constEnd(); ++it)
                if (!allowedItemKeys.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);

            const QString item = obj.value(u"item"_s).toString();
            const QString listing = obj.value(u"listing"_s).toString();
            const QString recording = obj.value(u"recording"_s).toString();
            const QString title = obj.value(u"title"_s).toString();
            const QString artist = obj.value(u"artist"_s).toString();
            const QString albumArtist = obj.value(u"album_artist"_s).toString();
            const QString album = obj.value(u"album"_s).toString();
            const QString date = obj.value(u"date"_s).toString();
            const QString codec = obj.value(u"codec"_s).toString();
            const QString attribution = obj.value(u"source_attribution"_s).toString();

            if ((item.isEmpty() && listing.isEmpty()) || title.isEmpty())
                return std::unexpected(u"invalid_library_request"_s);
            if (!validPlainText(item, 512, true) || !validPlainText(title, 512, false)
                || !validPlainText(artist) || !validPlainText(albumArtist) || !validPlainText(album)
                || !validPlainText(date, 64) || !validPlainText(codec, 64) || !validPlainText(attribution))
                return std::unexpected(u"invalid_library_request"_s);
            if (!listing.isEmpty() && !validTypeId(listing, "listing"))
                return std::unexpected(u"invalid_library_request"_s);
            if (!recording.isEmpty() && !validTypeId(recording, "recording"))
                return std::unexpected(u"invalid_library_request"_s);

            qint64 durationMs = 0, trackNumber = 0, discNumber = 0, sampleRate = 0, bitDepth = 0, channels = 0;
            if (obj.contains(u"duration_ms"_s) && !readNonNegativeInt(obj.value(u"duration_ms"_s), durationMs))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"track_number"_s) && !readNonNegativeInt(obj.value(u"track_number"_s), trackNumber, 9999))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"disc_number"_s) && !readNonNegativeInt(obj.value(u"disc_number"_s), discNumber, 999))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"sample_rate_hz"_s) && !readNonNegativeInt(obj.value(u"sample_rate_hz"_s), sampleRate, 20000000))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"bit_depth"_s) && !readNonNegativeInt(obj.value(u"bit_depth"_s), bitDepth, 128))
                return std::unexpected(u"invalid_library_request"_s);
            if (obj.contains(u"channels"_s) && !readNonNegativeInt(obj.value(u"channels"_s), channels, 64))
                return std::unexpected(u"invalid_library_request"_s);

            QString artRef, artSha;
            qint64 artW = 0, artH = 0;
            if (obj.contains(u"artwork"_s) && !obj.value(u"artwork"_s).isNull()) {
                if (!obj.value(u"artwork"_s).isObject())
                    return std::unexpected(u"invalid_library_request"_s);
                const auto artObj = obj.value(u"artwork"_s).toObject();
                static const QSet<QString> allowedArtKeys{u"ref"_s, u"sha256"_s, u"width"_s, u"height"_s, u"attribution"_s};
                for (auto it = artObj.constBegin(); it != artObj.constEnd(); ++it)
                    if (!allowedArtKeys.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);
                artRef = artObj.value(u"ref"_s).toString();
                if (!validPlainText(artRef, 512, false))
                    return std::unexpected(u"invalid_library_request"_s);
                if (artObj.contains(u"sha256"_s)) {
                    artSha = artObj.value(u"sha256"_s).toString();
                    if (!validHex64(artSha)) return std::unexpected(u"invalid_library_request"_s);
                }
                if (artObj.contains(u"width"_s) && (!readNonNegativeInt(artObj.value(u"width"_s), artW, 16384) || artW <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
                if (artObj.contains(u"height"_s) && (!readNonNegativeInt(artObj.value(u"height"_s), artH, 16384) || artH <= 0))
                    return std::unexpected(u"invalid_library_request"_s);
            }

            const QString mediaItem = item.isEmpty() ? listing : item;
            const QString mediaUri = MediaRef{extensionId, mediaItem}.toUri();

            auto body = object();
            auto display = object();
            setMember(display, "title", stringValue(title.toStdString()));
            setMember(display, "artist", stringValue(artist.toStdString()));
            setMember(display, "album", stringValue(album.toStdString()));
            setMember(display, "duration_ms", Value{static_cast<std::uint64_t>(durationMs)});
            setMember(body, "display", std::move(display));
            setMember(body, "recording", recording.isEmpty() ? Value{} : stringValue(recording.toStdString()));
            setMember(body, "status", stringValue(recording.isEmpty() ? "unresolved" : "resolved"));
            if (!listing.isEmpty()) {
                setMember(body, "bound_to", stringValue(listing.toStdString()));
                cmd.listingIds.push_back(listing.toStdString());
            }

            auto qFields = object();
            setMember(qFields, "extension", stringValue(extensionId.toStdString()));
            if (!connectionId.isEmpty()) setMember(qFields, "extension_connection", stringValue(connectionId.toStdString()));
            if (!listing.isEmpty()) setMember(qFields, "extension_listing", stringValue(listing.toStdString()));
            setMember(qFields, "media_uri", stringValue(mediaUri.toStdString()));
            setMember(qFields, "albumArtistName", stringValue(albumArtist.toStdString()));
            setMember(qFields, "date", stringValue(date.toStdString()));
            setMember(qFields, "codec", stringValue(codec.toStdString()));
            setMember(qFields, "trackNumber", Value{static_cast<std::uint64_t>(trackNumber)});
            setMember(qFields, "discNumber", Value{static_cast<std::uint64_t>(discNumber)});
            setMember(qFields, "sampleRateHz", Value{static_cast<std::uint64_t>(sampleRate)});
            setMember(qFields, "bitDepth", Value{static_cast<std::uint64_t>(bitDepth)});
            setMember(qFields, "channels", Value{static_cast<std::uint64_t>(channels)});
            if (!attribution.isEmpty()) setMember(qFields, "source_attribution", stringValue(attribution.toStdString()));
            if (!artRef.isEmpty()) {
                setMember(qFields, "artwork_ref", stringValue(artRef.toStdString()));
                if (!artSha.isEmpty()) setMember(qFields, "artwork_sha256", stringValue(artSha.toStdString()));
                if (artW > 0) setMember(qFields, "artwork_width", Value{static_cast<std::uint64_t>(artW)});
                if (artH > 0) setMember(qFields, "artwork_height", Value{static_cast<std::uint64_t>(artH)});
            }

            auto muzaitenExt = object();
            setMember(muzaitenExt, "queue", std::move(qFields));
            auto extensions = object();
            setMember(extensions, "org.muzaiten", std::move(muzaitenExt));
            setMember(body, "extensions", std::move(extensions));

            auto encoded = encodeRecord(body);
            cmd.occurrences.push_back({{}, {std::move(encoded)}});

            Track track;
            track.path = mediaUri;
            track.title = title;
            track.artistName = artist;
            track.albumArtistName = albumArtist;
            track.albumTitle = album;
            track.date = date;
            track.codec = codec;
            track.durationMs = durationMs;
            track.trackNumber = static_cast<int>(trackNumber);
            track.discNumber = static_cast<int>(discNumber);
            track.sampleRateHz = static_cast<int>(sampleRate);
            track.bitDepth = static_cast<int>(bitDepth);
            track.channels = static_cast<int>(channels);
            track.extensionListingId = listing;
            track.extensionConnectionId = connectionId;
            track.extensionArtworkRef = artRef;
            track.extensionArtworkSha256 = artSha;
            track.extensionArtworkWidth = static_cast<int>(artW);
            track.extensionArtworkHeight = static_cast<int>(artH);
            track.sourceAttribution = attribution;
            if (!recording.isEmpty()) {
                auto &cat = track.localCatalogue.emplace();
                cat.recording = recording;
            }
            parsed.enqueueTracks.append(std::move(track));
        }
        parsed.coreCommand.body = QueueCommand{std::move(cmd)};
        return parsed;
    }

    if (commandName == u"propose-link"_s) {
        static const QSet<QString> allowedArgs{u"listing"_s, u"recording"_s, u"evidence"_s};
        for (auto it = args.constBegin(); it != args.constEnd(); ++it)
            if (!allowedArgs.contains(it.key())) return std::unexpected(u"invalid_library_request"_s);

        const QString listing = args.value(u"listing"_s).toString();
        const QString recording = args.value(u"recording"_s).toString();
        if (!validTypeId(listing, "listing") || !validTypeId(recording, "recording"))
            return std::unexpected(u"invalid_library_request"_s);
        if (!args.value(u"evidence"_s).isObject() || args.value(u"evidence"_s).toObject().isEmpty())
            return std::unexpected(u"invalid_library_request"_s);

        auto cbor = jsonToCbor(args.value(u"evidence"_s));
        if (!cbor) return std::unexpected(cbor.error());
        auto encoded = encodeRecord(*cbor);
        if (encoded.empty() || encoded.size() > 16384)
            return std::unexpected(u"invalid_library_request"_s);

        ProposeListingLink proposal;
        proposal.extension = extensionId.toStdString();
        proposal.connection = connectionId.toStdString();
        proposal.listing = listing.toStdString();
        proposal.recording = recording.toStdString();
        proposal.evidence = std::move(encoded);
        parsed.coreCommand.body = std::move(proposal);
        return parsed;
    }

    return std::unexpected(u"invalid_library_request"_s);
}

QString mapCoreError(const CoreError &error)
{
    if (error.detail == "CORE-COMMAND-ID-REUSED") return u"command_conflict"_s;
    if (error.detail == "scope_denied") return u"scope_denied"_s;
    switch (error.code) {
    case CoreErrorCode::StaleRevision: return u"stale_revision"_s;
    case CoreErrorCode::Unheld: return u"unknown_subject"_s;
    case CoreErrorCode::Busy: return u"extension_busy"_s;
    case CoreErrorCode::Unopened:
    case CoreErrorCode::Storage:
    case CoreErrorCode::RecoveryRequired:
    case CoreErrorCode::MigrationRequired: return u"storage_unavailable"_s;
    case CoreErrorCode::Cancelled: return u"canceled"_s;
    default: return u"invalid_library_request"_s;
    }
}

QJsonObject formatCommandReply(const ParsedCommand &parsed,
                               const CoreCommandOutcome &outcome,
                               const std::optional<ExtensionConnectionRef> &connection)
{
    QJsonObject reply = connection ? connection->toJson() : QJsonObject{};
    reply.insert(u"operation_id"_s, parsed.operationId);
    if (outcome.acceptedFrontier)
        reply.insert(u"revision"_s, static_cast<qint64>(*outcome.acceptedFrontier));
    reply.insert(u"replayed"_s, outcome.replayed);
    if (parsed.commandName == u"enqueue"_s) {
        QJsonArray occurrences;
        for (const auto &id : outcome.occurrenceIds)
            occurrences.append(QString::fromStdString(id));
        reply.insert(u"occurrences"_s, occurrences);
    } else if (parsed.commandName == u"propose-link"_s && outcome.linkProposal) {
        reply.insert(u"link"_s, QString::fromStdString(outcome.linkProposal->link));
        reply.insert(u"evidence"_s, QString::fromStdString(outcome.linkProposal->evidence));
        reply.insert(u"state"_s, QString::fromStdString(outcome.linkProposal->state));
    }
    return reply;
}

} // namespace ExtensionLibrary
