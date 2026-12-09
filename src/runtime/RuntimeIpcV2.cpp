#include "runtime/RuntimeIpcV2.h"

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "core/Album.h"
#include "core/Artist.h"
#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/MusicSort.h"
#include "core/Playlist.h"
#include "core/QueuePlaylistDiff.h"
#include "core/Rating.h"
#include "core/ScanRoot.h"
#include "core/TrackJson.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionSecrets.h"
#include "fs/FilePublish.h"
#include "fs/LinkRoot.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "reco/RadioSession.h"
#include "reco/TasteProfile.h"
#include "runtime/AnalysisService.h"
#include "runtime/LibraryReader.h"
#include "runtime/LocalCatalogue.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/RatingSyncService.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkSizing.h"
#include "scanner/LibraryScanner.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QScopeGuard>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <utility>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif

namespace {

constexpr int kDefaultListLimit = 500;
constexpr int kMaxCollectionLimit = 10'000'000;
constexpr int kDefaultSearchLimit = 100;
constexpr int kDefaultHistoryLimit = 100;
constexpr int kDefaultSnapshotLimit = 200;
constexpr qsizetype kMaxArtworkNegativeCacheEntries = 4096;

QJsonObject makeError(const QString &message, const QString &code = {})
{
    QJsonObject out{{QStringLiteral("error"), message}};
    if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
    return out;
}

int parseClampedInt(const QJsonObject &args, const QString &key, int fallback, int minVal, int maxVal)
{
    if (!args.contains(key)) return fallback;
    const qint64 raw = args.value(key).toInteger(fallback);
    return static_cast<int>(std::clamp<qint64>(raw, minVal, maxVal));
}

// Computes [start, end) slice bounds for a collection of `total` items.
// `limit == 0` is unbounded and returns all items from `start` through `total`.
std::pair<int, int> computeCollectionSlice(int total, int offset, int limit) noexcept
{
    const int start = std::clamp(offset, 0, total);
    if (limit <= 0) {
        return {start, total};
    }
    const int remaining = total - start;
    return {start, start + std::min(remaining, limit)};
}

ExtensionArtwork::Size extensionArtworkSizeForPixels(int requestedPx) noexcept
{
    if (requestedPx <= 48) return ExtensionArtwork::Size::Row;
    if (requestedPx <= 128) return ExtensionArtwork::Size::Header;
    return ExtensionArtwork::Size::Detail;
}

QString localArtworkNegativeKey(const QString &directory, const QString &filePath, int snappedSize)
{
    return directory + QLatin1Char('\x1f') + filePath + QLatin1Char('\x1f') + QString::number(snappedSize);
}

QString extensionArtworkNegativeKey(const QString &extensionId, const QString &connectionId,
                                    const QString &artworkRef, const QString &sha256,
                                    ExtensionArtwork::Size size)
{
    return extensionId + QLatin1Char('\x1f') + connectionId + QLatin1Char('\x1f')
        + artworkRef + QLatin1Char('\x1f') + sha256 + QLatin1Char('\x1f')
        + QString::number(static_cast<int>(size));
}

QString hashHexShort(const QString &input)
{
    return QString::fromLatin1(QCryptographicHash::hash(input.toUtf8(), QCryptographicHash::Sha256).toHex().left(32));
}

QString sanitizeArtworkFilename(const QString &cacheKey)
{
    QString safe;
    safe.reserve(cacheKey.size());
    for (const QChar ch : cacheKey) {
        if ((ch >= QLatin1Char('a') && ch <= QLatin1Char('z'))
            || (ch >= QLatin1Char('A') && ch <= QLatin1Char('Z'))
            || (ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
            || ch == QLatin1Char('-') || ch == QLatin1Char('_')) {
            safe.append(ch);
        } else {
            safe.append(QLatin1Char('_'));
        }
    }
    if (safe.isEmpty() || safe.size() > 160) {
        return QString::fromLatin1(QCryptographicHash::hash(cacheKey.toUtf8(), QCryptographicHash::Sha256).toHex());
    }
    return safe;
}

QString playlistItemStatusName(PlaylistItemStatus status)
{
    switch (status) {
    case PlaylistItemStatus::Matched: return QStringLiteral("matched");
    case PlaylistItemStatus::Missing: return QStringLiteral("missing");
    case PlaylistItemStatus::Pending: return QStringLiteral("pending");
    case PlaylistItemStatus::MultiMatch: return QStringLiteral("multi_match");
    case PlaylistItemStatus::Approximate: return QStringLiteral("approximate");
    }
    return QStringLiteral("matched");
}

// Convert sorted UTF-16 QChar positions from Search::highlightPositions into
// coalesced UTF-8 byte-offset [start, end] pairs for the given string.
QJsonArray utf8HighlightSpans(const QString &text, const QVector<int> &utf16Positions)
{
    QJsonArray out;
    if (text.isEmpty() || utf16Positions.isEmpty()) return out;

    const qsizetype len = text.size();
    QVector<int> byteStart(len);
    QVector<int> byteEnd(len);
    int byteOff = 0;
    for (qsizetype i = 0; i < len; ++i) {
        const QChar ch = text.at(i);
        if (ch.isHighSurrogate() && i + 1 < len && text.at(i + 1).isLowSurrogate()) {
            byteStart[i] = byteOff;
            byteEnd[i] = byteOff + 4;
            byteStart[i + 1] = byteOff;
            byteEnd[i + 1] = byteOff + 4;
            byteOff += 4;
            ++i;
            continue;
        }
        const ushort u = ch.unicode();
        const int width = u < 0x80 ? 1 : (u < 0x800 ? 2 : 3);
        byteStart[i] = byteOff;
        byteEnd[i] = byteOff + width;
        byteOff += width;
    }

    int curStart = -1;
    int curEnd = -1;
    for (const int pos : utf16Positions) {
        if (pos < 0 || pos >= static_cast<int>(len)) continue;
        const int s = byteStart.at(pos);
        const int e = byteEnd.at(pos);
        if (curStart < 0) {
            curStart = s;
            curEnd = e;
        } else if (s <= curEnd) {
            curEnd = std::max(curEnd, e);
        } else {
            out.append(QJsonArray{curStart, curEnd});
            curStart = s;
            curEnd = e;
        }
    }
    if (curStart >= 0) {
        out.append(QJsonArray{curStart, curEnd});
    }
    return out;
}

QJsonObject computeResultSpans(const Track &track, const Search::SearchQuery &query, bool fuzzy)
{
    const QString title = track.title.isEmpty() && !track.path.isEmpty() ? track.filename : track.title;
    const QString path = TrackJson::publicPath(track.path);
    return {
        {QStringLiteral("title"),
         utf8HighlightSpans(title, Search::highlightPositions(title, query, Search::HighlightField::Title, fuzzy))},
        {QStringLiteral("artist"),
         utf8HighlightSpans(track.artistName,
                            Search::highlightPositions(track.artistName, query, Search::HighlightField::Artist, fuzzy))},
        {QStringLiteral("album"),
         utf8HighlightSpans(track.albumTitle,
                            Search::highlightPositions(track.albumTitle, query, Search::HighlightField::Album, fuzzy))},
        {QStringLiteral("path"),
         utf8HighlightSpans(path, Search::highlightPositions(path, query, Search::HighlightField::Path, fuzzy))},
    };
}

QString subjectKindName(ExtensionCatalogue::SubjectKind kind)
{
    using ExtensionCatalogue::SubjectKind;
    switch (kind) {
    case SubjectKind::Track: return QStringLiteral("track");
    case SubjectKind::Recording: return QStringLiteral("recording");
    case SubjectKind::Release: return QStringLiteral("release");
    case SubjectKind::ReleaseGroup: return QStringLiteral("release_group");
    case SubjectKind::Artist: return QStringLiteral("artist");
    case SubjectKind::Work: return QStringLiteral("work");
    case SubjectKind::Playlist: return QStringLiteral("playlist");
    case SubjectKind::Genre: return QStringLiteral("genre");
    case SubjectKind::Link: return QStringLiteral("link");
    }
    return QStringLiteral("track");
}

std::optional<ExtensionCatalogue::SubjectKind> parseSubjectKind(const QString &name)
{
    using ExtensionCatalogue::SubjectKind;
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("track")) return SubjectKind::Track;
    if (lower == QLatin1String("recording")) return SubjectKind::Recording;
    if (lower == QLatin1String("release") || lower == QLatin1String("album")) return SubjectKind::Release;
    if (lower == QLatin1String("release_group") || lower == QLatin1String("release-group")) return SubjectKind::ReleaseGroup;
    if (lower == QLatin1String("artist")) return SubjectKind::Artist;
    if (lower == QLatin1String("work")) return SubjectKind::Work;
    if (lower == QLatin1String("playlist")) return SubjectKind::Playlist;
    if (lower == QLatin1String("genre")) return SubjectKind::Genre;
    if (lower == QLatin1String("link")) return SubjectKind::Link;
    return std::nullopt;
}

QString reportedScopeName(ExtensionCatalogue::ReportedScope scope)
{
    switch (scope) {
    case ExtensionCatalogue::ReportedScope::Unspecified: return QStringLiteral("unspecified");
    case ExtensionCatalogue::ReportedScope::Account: return QStringLiteral("account");
    case ExtensionCatalogue::ReportedScope::Public: return QStringLiteral("public");
    }
    return QStringLiteral("unspecified");
}

QString playabilityName(ExtensionCatalogue::Playability p)
{
    switch (p) {
    case ExtensionCatalogue::Playability::Unknown: return QStringLiteral("unknown");
    case ExtensionCatalogue::Playability::Playable: return QStringLiteral("playable");
    case ExtensionCatalogue::Playability::Unplayable: return QStringLiteral("unplayable");
    }
    return QStringLiteral("unknown");
}

template <typename T>
const T *factValue(const ExtensionCatalogue::Fact<T> &fact)
{
    return std::get_if<T>(&fact);
}

QJsonObject referenceToJson(const ExtensionCatalogue::Reference &ref)
{
    return {
        {QStringLiteral("service"), ref.service},
        {QStringLiteral("item"), ref.item},
        {QStringLiteral("key"), ref.key},
    };
}

QJsonObject catalogueItemToJson(const ExtensionCatalogue::Item &item)
{
    QJsonObject src = referenceToJson(item.source.ref);
    src.insert(QStringLiteral("scope"), reportedScopeName(item.source.reportedScope));

    QJsonObject obj{
        {QStringLiteral("source"), src},
        {QStringLiteral("kind"), subjectKindName(item.kind)},
        {QStringLiteral("playable"), playabilityName(item.playability())},
        {QStringLiteral("deliverable"), item.isDeliverable()},
        {QStringLiteral("delivering_key"), item.deliveringKey()},
    };

    if (const auto *title = factValue(item.fields.title)) obj.insert(QStringLiteral("title"), *title);
    if (const auto *name = factValue(item.fields.name)) obj.insert(QStringLiteral("name"), *name);
    if (const auto *rel = factValue(item.fields.released)) obj.insert(QStringLiteral("released"), *rel);
    if (const auto *origRel = factValue(item.fields.originalReleased)) obj.insert(QStringLiteral("original_released"), *origRel);
    if (const auto *ver = factValue(item.fields.version)) obj.insert(QStringLiteral("version"), *ver);
    if (const auto *dur = factValue(item.fields.durationMs)) obj.insert(QStringLiteral("duration_ms"), static_cast<qint64>(*dur));
    if (const auto *exp = factValue(item.fields.explicitContent)) obj.insert(QStringLiteral("explicit"), *exp);
    if (const auto *sup = factValue(item.supplier)) obj.insert(QStringLiteral("supplier"), *sup);

    if (const auto *credits = factValue(item.fields.credits)) {
        QJsonArray arr;
        QString joined;
        for (const auto &c : *credits) {
            QJsonObject co{{QStringLiteral("name"), c.name}};
            if (c.join) co.insert(QStringLiteral("join"), *c.join);
            if (c.artist) {
                QJsonObject a = referenceToJson(c.artist->ref);
                a.insert(QStringLiteral("scope"), reportedScopeName(c.artist->reportedScope));
                co.insert(QStringLiteral("artist"), a);
            }
            arr.append(co);
            joined += c.name;
            if (c.join) joined += *c.join;
        }
        obj.insert(QStringLiteral("credits"), arr);
        if (!joined.isEmpty()) obj.insert(QStringLiteral("artist"), joined);
    }
    if (const auto *genres = factValue(item.fields.genres)) {
        obj.insert(QStringLiteral("genres"), QJsonArray::fromStringList(QStringList(genres->cbegin(), genres->cend())));
    }
    if (const auto *labels = factValue(item.fields.labels)) {
        obj.insert(QStringLiteral("labels"), QJsonArray::fromStringList(QStringList(labels->cbegin(), labels->cend())));
    }
    if (item.trackNumber) obj.insert(QStringLiteral("track_number"), *item.trackNumber);
    if (item.discNumber) obj.insert(QStringLiteral("disc_number"), *item.discNumber);
    if (!item.likeStatus.isEmpty()) obj.insert(QStringLiteral("like_status"), item.likeStatus);

    if (item.artwork) {
        QJsonObject art{
            {QStringLiteral("ref"), item.artwork->ref},
            {QStringLiteral("handle"), item.artwork->handle.isNull()
                ? QString{}
                : item.artwork->handle.toString(QUuid::WithoutBraces)},
        };
        if (item.artwork->sha256) art.insert(QStringLiteral("sha256"), QString::fromLatin1(item.artwork->sha256->toHex()));
        if (item.artwork->width) art.insert(QStringLiteral("width"), *item.artwork->width);
        if (item.artwork->height) art.insert(QStringLiteral("height"), *item.artwork->height);
        obj.insert(QStringLiteral("artwork"), art);
    }
    if (item.release) {
        QJsonObject rel{{QStringLiteral("title"), item.release->title}};
        if (item.release->ref) rel.insert(QStringLiteral("ref"), referenceToJson(*item.release->ref));
        obj.insert(QStringLiteral("release"), rel);
    }
    if (item.listing) {
        QJsonObject l = referenceToJson(item.listing->source.ref);
        l.insert(QStringLiteral("scope"), reportedScopeName(item.listing->source.reportedScope));
        l.insert(QStringLiteral("playable"), playabilityName(item.listing->playable));
        if (const auto *form = factValue(item.listing->form)) l.insert(QStringLiteral("form"), *form);
        if (!item.listing->identifiers.isEmpty()) {
            l.insert(QStringLiteral("identifiers"),
                     QJsonArray::fromStringList(QStringList(item.listing->identifiers.cbegin(), item.listing->identifiers.cend())));
        }
        if (const auto *qual = factValue(item.listing->quality)) {
            QJsonArray qa;
            for (const auto &r : *qual) {
                QJsonObject ro;
                if (r.codec) ro.insert(QStringLiteral("codec"), *r.codec);
                if (r.bitDepth) ro.insert(QStringLiteral("bit_depth"), static_cast<qint64>(*r.bitDepth));
                if (r.sampleRateHz) ro.insert(QStringLiteral("sample_rate_hz"), static_cast<qint64>(*r.sampleRateHz));
                if (r.channels) ro.insert(QStringLiteral("channels"), static_cast<qint64>(*r.channels));
                if (r.bitrateKbps) ro.insert(QStringLiteral("bitrate_kbps"), static_cast<qint64>(*r.bitrateKbps));
                qa.append(ro);
            }
            l.insert(QStringLiteral("quality"), qa);
        }
        obj.insert(QStringLiteral("listing"), l);
    }
    return obj;
}

QJsonObject componentToJson(const ExtensionCatalogue::Component &c)
{
    using K = ExtensionCatalogue::Component::Kind;
    using A = ExtensionCatalogue::Component::Action;
    QString kindName = QStringLiteral("text");
    switch (c.kind) {
    case K::Group: kindName = QStringLiteral("group"); break;
    case K::Heading: kindName = QStringLiteral("heading"); break;
    case K::Header: kindName = QStringLiteral("header"); break;
    case K::Text: kindName = QStringLiteral("text"); break;
    case K::List: kindName = QStringLiteral("list"); break;
    case K::Grid: kindName = QStringLiteral("grid"); break;
    case K::Action: kindName = QStringLiteral("action"); break;
    }
    QString actionName = QStringLiteral("unavailable");
    switch (c.action) {
    case A::OpenDestination: actionName = QStringLiteral("open_destination"); break;
    case A::Search: actionName = QStringLiteral("search"); break;
    case A::Enqueue: actionName = QStringLiteral("enqueue"); break;
    case A::PlayNext: actionName = QStringLiteral("play_next"); break;
    case A::PlayNow: actionName = QStringLiteral("play_now"); break;
    case A::Rate: actionName = QStringLiteral("rate"); break;
    case A::Prefer: actionName = QStringLiteral("prefer"); break;
    case A::Invoke: actionName = QStringLiteral("invoke"); break;
    case A::Unavailable: actionName = QStringLiteral("unavailable"); break;
    }

    QJsonObject obj{
        {QStringLiteral("kind"), kindName},
        {QStringLiteral("text"), c.text},
    };
    if (!c.subtitle.isEmpty()) obj.insert(QStringLiteral("subtitle"), c.subtitle);
    if (!c.target.isEmpty()) obj.insert(QStringLiteral("target"), c.target);
    if (c.kind == K::Action) {
        obj.insert(QStringLiteral("action"), actionName);
        obj.insert(QStringLiteral("action_index"), c.actionIndex);
        if (c.actionRow >= 0) obj.insert(QStringLiteral("action_row"), c.actionRow);
        if (c.rating >= 0) obj.insert(QStringLiteral("rating"), c.rating);
        if (!c.preference.isEmpty()) obj.insert(QStringLiteral("preference"), c.preference);
    }
    if (!c.rows.isEmpty()) {
        QJsonArray rowsArr;
        for (const int r : c.rows) rowsArr.append(r);
        obj.insert(QStringLiteral("rows"), rowsArr);
    }
    if (c.subject) {
        obj.insert(QStringLiteral("subject"), QJsonObject{
            {QStringLiteral("row"), c.subject->row},
            {QStringLiteral("cover"), c.subject->cover},
        });
    }
    if (!c.children.isEmpty()) {
        QJsonArray childrenArr;
        for (const auto &child : c.children) childrenArr.append(componentToJson(child));
        obj.insert(QStringLiteral("children"), childrenArr);
    }
    return obj;
}

QJsonObject catalogueResultToJson(const QUuid &routeId, quint64 serial, const ExtensionCatalogue::Result &res)
{
    QString modeName = QStringLiteral("flat");
    switch (res.presentation.mode) {
    case ExtensionCatalogue::Presentation::Mode::Flat: modeName = QStringLiteral("flat"); break;
    case ExtensionCatalogue::Presentation::Mode::Layout: modeName = QStringLiteral("layout"); break;
    case ExtensionCatalogue::Presentation::Mode::Fallback: modeName = QStringLiteral("fallback"); break;
    }
    QJsonArray comps;
    for (const auto &c : res.presentation.components) comps.append(componentToJson(c));

    QJsonObject out{
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("serial"), static_cast<qint64>(serial)},
        {QStringLiteral("session"), QJsonObject{
            {QStringLiteral("extension_id"), res.session.extension},
            {QStringLiteral("connection_id"), res.session.connection.id},
            {QStringLiteral("connection_generation"), res.session.connection.generation},
            {QStringLiteral("process_generation"), static_cast<qint64>(res.session.processGeneration)},
        }},
        {QStringLiteral("presentation"), QJsonObject{
            {QStringLiteral("mode"), modeName},
            {QStringLiteral("components"), comps},
        }},
    };

    if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("page"));
        QJsonArray items;
        for (const auto &it : page->items) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"),
                   page->next.isNull() ? QString{} : page->next.toString(QUuid::WithoutBraces));
        out.insert(QStringLiteral("has_more"), !page->next.isNull());
        if (page->totalCount) out.insert(QStringLiteral("total_count"), *page->totalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
    } else if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&res.content)) {
        out.insert(QStringLiteral("kind"), QStringLiteral("item"));
        out.insert(QStringLiteral("item"), catalogueItemToJson(*rootItem));
        QJsonArray items;
        for (const auto &it : res.detailItems) items.append(catalogueItemToJson(it));
        out.insert(QStringLiteral("items"), items);
        out.insert(QStringLiteral("next_cursor"),
                   res.detailNext.isNull() ? QString{} : res.detailNext.toString(QUuid::WithoutBraces));
        out.insert(QStringLiteral("has_more"), !res.detailNext.isNull());
        if (res.detailTotalCount) out.insert(QStringLiteral("total_count"), *res.detailTotalCount);
        else out.insert(QStringLiteral("total_count"), QJsonValue::Null);
        out.insert(QStringLiteral("detail_dynamic"), res.detailDynamic);
    }
    return out;
}

void wipeQString(QString &text)
{
    if (!text.isEmpty()) {
        auto *ptr = reinterpret_cast<volatile unsigned char *>(text.data());
        const qsizetype byteCount = text.size() * static_cast<qsizetype>(sizeof(QChar));
        for (qsizetype i = 0; i < byteCount; ++i) {
            ptr[i] = 0;
        }
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    text.clear();
}

QString extensionIdFromArgs(const QJsonObject &args)
{
    QString id = args.value(QStringLiteral("id")).toString().trimmed();
    if (id.isEmpty()) {
        id = args.value(QStringLiteral("extension_id")).toString().trimmed();
    }
    return id;
}

QString signInStateName(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return QStringLiteral("idle");
    }
    switch (state) {
    case Pending: return QStringLiteral("pending");
    case Finished: return QStringLiteral("finished");
    case Cancelled: return QStringLiteral("cancelled");
    case TimedOut: return QStringLiteral("timed_out");
    case Unavailable: return QStringLiteral("unavailable");
    case Failed: return QStringLiteral("failed");
    case Invalidated: return QStringLiteral("invalidated");
    }
    return QStringLiteral("unavailable");
}

QString signInStateMessage(ExtensionSignIn::State state, bool hasSession)
{
    using enum ExtensionSignIn::State;
    if (!hasSession && state == Unavailable) {
        return {};
    }
    switch (state) {
    case Pending: return QStringLiteral("Waiting for the extension's sign-in request.");
    case Finished: return QStringLiteral("Sign-in interaction finished. Checking account readiness.");
    case Cancelled: return QStringLiteral("Sign-in cancelled.");
    case TimedOut: return QStringLiteral("Sign-in timed out.");
    case Unavailable: return QStringLiteral("Native sign-in is unavailable for this connection.");
    case Failed: return QStringLiteral("The extension could not complete sign-in.");
    case Invalidated: return QStringLiteral("Sign-in ended because the extension or connection changed.");
    }
    return {};
}

QJsonObject serializeSignInView(const QString &extensionId, const ExtensionSignIn::View &view, bool hasSession)
{
    using namespace ExtensionSignIn;
    const bool active = view.state == State::Pending;
    const bool done = hasSession && view.state != State::Pending;
    const bool succeeded = view.state == State::Finished;
    const QString stateStr = signInStateName(view.state, hasSession);
    QString stage = stateStr;
    QString statusText = signInStateMessage(view.state, hasSession);
    QString errorText;
    if (hasSession && (view.state == State::TimedOut || view.state == State::Unavailable
                       || view.state == State::Failed || view.state == State::Invalidated)) {
        errorText = statusText;
    }

    QString message = statusText;
    QString ticket;
    bool waiting = false;
    QString promptKind;
    QString actionLabel;
    QString promptLabel;
    bool promptSecret = false;
    QString inputKind;
    bool canAnswer = false;
    bool canLaunch = false;
    QString launchUrl;
    QString verificationUri;
    QString userCode;
    QJsonArray choicesArr;
    QJsonArray fieldsArr;

    if (active && !view.prompt) {
        stage = QStringLiteral("waiting");
    } else if (view.prompt) {
        const Prompt &prompt = *view.prompt;
        ticket = prompt.ticket;
        waiting = prompt.waiting;
        if (!prompt.purpose.isEmpty()) {
            message = prompt.purpose;
        }
        if (std::holds_alternative<Confirm>(prompt.form)) {
            stage = QStringLiteral("confirm");
            promptKind = QStringLiteral("confirm");
            actionLabel = QStringLiteral("Confirm");
            promptLabel = QStringLiteral("Confirm");
            statusText = message;
            canAnswer = true;
        } else if (const auto *choose = std::get_if<Choose>(&prompt.form)) {
            stage = QStringLiteral("choose");
            promptKind = QStringLiteral("choose");
            actionLabel = QStringLiteral("Continue");
            promptLabel = QStringLiteral("Choose an option");
            statusText = message;
            canAnswer = true;
            for (const auto &opt : choose->options) {
                choicesArr.append(QJsonObject{
                    {QStringLiteral("id"), opt.id},
                    {QStringLiteral("label"), opt.label},
                });
            }
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), QStringLiteral("choice")},
                {QStringLiteral("masked"), false},
                {QStringLiteral("required"), true},
                {QStringLiteral("options"), choicesArr},
            });
        } else if (const auto *open = std::get_if<OpenUrl>(&prompt.form)) {
            stage = QStringLiteral("open_url");
            promptKind = QStringLiteral("open_url");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Browser sign-in");
            launchUrl = open->url.toString(QUrl::FullyEncoded);
            verificationUri = launchUrl;
            statusText = QStringLiteral("Open %1 in the browser?").arg(open->url.authority());
            canLaunch = true;
        } else if (std::holds_alternative<Loopback>(prompt.form)) {
            stage = prompt.waiting ? QStringLiteral("loopback_waiting") : QStringLiteral("loopback");
            promptKind = QStringLiteral("loopback_wait");
            actionLabel = QStringLiteral("Wait for callback");
            promptLabel = QStringLiteral("Browser callback");
            statusText = prompt.waiting ? QStringLiteral("Waiting for the browser callback.") : message;
            canAnswer = !prompt.waiting;
        } else if (const auto *device = std::get_if<DeviceCode>(&prompt.form)) {
            stage = QStringLiteral("device_code");
            promptKind = QStringLiteral("device_code");
            actionLabel = QStringLiteral("Open browser");
            promptLabel = QStringLiteral("Device code");
            launchUrl = device->url.toString(QUrl::FullyEncoded);
            verificationUri = launchUrl;
            userCode = device->code;
            statusText = QStringLiteral("Copy or note this code before opening the browser.");
            canLaunch = true;
        } else if (const auto *masked = std::get_if<MaskedInput>(&prompt.form)) {
            stage = QStringLiteral("masked_input");
            promptKind = QStringLiteral("masked_input");
            actionLabel = QStringLiteral("Submit");
            inputKind = masked->credential;
            promptLabel = masked->credential == QLatin1String("password")
                ? QStringLiteral("Password")
                : (masked->credential == QLatin1String("token")
                    ? QStringLiteral("Access token")
                    : QStringLiteral("One-time code"));
            promptSecret = true;
            statusText = message;
            canAnswer = true;
            fieldsArr.append(QJsonObject{
                {QStringLiteral("id"), QStringLiteral("value")},
                {QStringLiteral("label"), promptLabel},
                {QStringLiteral("kind"), inputKind},
                {QStringLiteral("masked"), true},
                {QStringLiteral("required"), true},
                {QStringLiteral("max_bytes"), 1024},
            });
        }
    }

    const QString title = view.extensionName.isEmpty()
        ? QStringLiteral("Sign in")
        : QStringLiteral("Sign in to %1").arg(view.extensionName);

    return {
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("extension_name"), view.extensionName},
        {QStringLiteral("connection_id"), view.connectionId},
        {QStringLiteral("active"), active},
        {QStringLiteral("state"), stateStr},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("title"), title},
        {QStringLiteral("message"), message},
        {QStringLiteral("status_text"), statusText},
        {QStringLiteral("error"), errorText},
        {QStringLiteral("done"), done},
        {QStringLiteral("succeeded"), succeeded},
        {QStringLiteral("ticket"), ticket},
        {QStringLiteral("waiting"), waiting},
        {QStringLiteral("prompt_kind"), promptKind},
        {QStringLiteral("action_label"), actionLabel},
        {QStringLiteral("prompt_label"), promptLabel},
        {QStringLiteral("prompt_secret"), promptSecret},
        {QStringLiteral("input_kind"), inputKind},
        {QStringLiteral("can_answer"), canAnswer},
        {QStringLiteral("can_launch"), canLaunch},
        {QStringLiteral("can_cancel"), active},
        {QStringLiteral("launch_url"), launchUrl},
        {QStringLiteral("verification_uri"), verificationUri},
        {QStringLiteral("user_code"), userCode},
        {QStringLiteral("choices"), choicesArr},
        {QStringLiteral("fields"), fieldsArr},
    };
}

QString vaultBackendRpcName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("memory");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("passphrase");
    }
    return QStringLiteral("keyring");
}

QString vaultBackendDisplayName(ExtensionSecretBackend backend)
{
    switch (backend) {
    case ExtensionSecretBackend::Keyring: return QStringLiteral("OS keyring");
    case ExtensionSecretBackend::SessionMemory: return QStringLiteral("Memory for this session");
    case ExtensionSecretBackend::Passphrase: return QStringLiteral("Passphrase vault");
    }
    return QStringLiteral("OS keyring");
}

std::optional<ExtensionSecretBackend> parseVaultBackend(const QString &name)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("keyring")) return ExtensionSecretBackend::Keyring;
    if (lower == QLatin1String("passphrase")) return ExtensionSecretBackend::Passphrase;
    if (lower == QLatin1String("memory") || lower == QLatin1String("session-memory")
        || lower == QLatin1String("session_memory")) {
        return ExtensionSecretBackend::SessionMemory;
    }
    return std::nullopt;
}

QString vaultResultName(ExtensionSecrets::Result result)
{
    using R = ExtensionSecrets::Result;
    switch (result) {
    case R::Ok: return QStringLiteral("ok");
    case R::Missing: return QStringLiteral("missing");
    case R::Locked: return QStringLiteral("locked");
    case R::Denied: return QStringLiteral("denied");
    case R::Unavailable: return QStringLiteral("unavailable");
    case R::Busy: return QStringLiteral("busy");
    case R::Cancelled: return QStringLiteral("cancelled");
    case R::ReadOnly: return QStringLiteral("read_only");
    case R::Damaged: return QStringLiteral("damaged");
    case R::Unsupported: return QStringLiteral("unsupported");
    case R::AuthenticationFailed: return QStringLiteral("authentication_failed");
    case R::InvalidPassphrase: return QStringLiteral("invalid_passphrase");
    case R::WrongProfile: return QStringLiteral("wrong_profile");
    case R::Conflict: return QStringLiteral("conflict");
    case R::VolatileDestination: return QStringLiteral("volatile_destination");
    }
    return QStringLiteral("unavailable");
}

QString vaultStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == ExtensionSecretBackend::SessionMemory) {
        return QStringLiteral("Stored in memory for this session only.");
    }
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
    case ExtensionSecretHealth::Ready:
        return QStringLiteral("Managed automatically by your desktop OS keyring.");
    case ExtensionSecretHealth::Locked:
        return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied:
        return QStringLiteral("The OS keyring denied access.");
    default:
        return QStringLiteral("OS keyring unavailable. Switch to Passphrase vault or Memory for this session.");
    }
}

QString vaultStateDescription(ExtensionSecrets::VaultState vault, ExtensionSecretBackend backend, bool vaultExists)
{
    using R = ExtensionSecrets::Result;
    if (vault.opening) {
        return QStringLiteral("Checking passphrase vault...");
    }
    if (backend != ExtensionSecretBackend::Passphrase) {
        if (vault.unlocked) {
            return QStringLiteral("Passphrase vault unlocked (not active while %1 is selected).")
                .arg(vaultBackendDisplayName(backend));
        }
        if (vault.result == R::Ok || vault.result == R::Missing || vault.result == R::Locked) {
            return QStringLiteral("Passphrase vault is optional. Use it only if your desktop has no OS keyring or you want to copy credentials.");
        }
    }
    switch (vault.result) {
    case R::Ok:
    case R::Missing:
        if (vault.unlocked) return QStringLiteral("Passphrase vault unlocked.");
        return QStringLiteral("Create a passphrase vault for this profile.");
    case R::Locked:
        return vaultExists
            ? QStringLiteral("The passphrase vault is locked.")
            : QStringLiteral("Create a passphrase vault for this profile.");
    case R::Denied: return QStringLiteral("Check the passphrase vault's file permissions.");
    case R::VolatileDestination:
    case R::Unavailable: return QStringLiteral("The passphrase vault is unavailable.");
    case R::ReadOnly: return QStringLiteral("The passphrase vault is read-only.");
    case R::Damaged: return QStringLiteral("The passphrase vault is damaged.");
    case R::Unsupported: return QStringLiteral("This passphrase vault format or KDF is unsupported.");
    case R::WrongProfile: return QStringLiteral("The passphrase vault belongs to a different profile.");
    case R::AuthenticationFailed:
        return QStringLiteral("The passphrase did not authenticate this vault. Check the passphrase and try again.");
    case R::InvalidPassphrase:
        return QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text.");
    case R::Conflict: return QStringLiteral("A passphrase vault already exists. Use Unlock vault.");
    case R::Busy: return QStringLiteral("Credential storage is busy. Try again.");
    case R::Cancelled: return QStringLiteral("The vault operation was cancelled.");
    }
    return QStringLiteral("The passphrase vault is unavailable.");
}

QJsonObject albumToJson(const Album &album, const QString &representativePath)
{
    const QString selectionKey = album.selectionKey();
    return {
        {QStringLiteral("id"), album.id},
        {QStringLiteral("selection_key"), selectionKey},
        {QStringLiteral("title"), album.title},
        {QStringLiteral("album_artist"), album.albumArtistName},
        {QStringLiteral("date"), album.date},
        {QStringLiteral("original_date"), album.originalDate},
        {QStringLiteral("track_count"), album.trackCount},
        {QStringLiteral("representative_dir"), album.representativeDir},
        {QStringLiteral("representative_path"), representativePath},
        {QStringLiteral("artwork_token"),
         RuntimeIpcV2::artworkTokenForAlbum(album.representativeDir, representativePath, selectionKey)},
        {QStringLiteral("effective_rating"), album.effectiveRating0To100},
        {QStringLiteral("has_user_rating"), album.hasUserRating},
        {QStringLiteral("average_rating"), album.averageRating0To100},
        {QStringLiteral("added_mtime"), album.addedMtime},
    };
}

QJsonObject playlistSummaryToJson(const Playlist &pl, qint64 totalDurationMs, bool isCore)
{
    QJsonObject obj{
        {QStringLiteral("id"), pl.id},
        {QStringLiteral("name"), pl.name},
        {QStringLiteral("comment"), pl.comment},
        {QStringLiteral("track_count"), pl.itemCount},
        {QStringLiteral("total_duration_ms"), totalDurationMs},
        {QStringLiteral("created_at"), pl.createdAt},
        {QStringLiteral("updated_at"), pl.updatedAt},
        {QStringLiteral("is_core"), isCore},
    };
    if (!pl.coreId.isEmpty()) obj.insert(QStringLiteral("core_id"), pl.coreId);
    return obj;
}

PlaylistItem playlistItemFromTrack(const Track &track)
{
    PlaylistItem item;
    item.trackPath = track.path;
    item.titleSnapshot = track.title.isEmpty() ? track.filename : track.title;
    item.artistSnapshot = track.artistName;
    item.albumSnapshot = track.albumTitle;
    item.durationMs = track.durationMs;
    item.status = PlaylistItemStatus::Matched;
    item.localFile = track.localFile;
    item.localCatalogue = track.localCatalogue;
    item.extensionListing = track.extensionListing;
    if (track.localCatalogue) {
        item.recordingId = track.localCatalogue->recording;
    }
    if (track.localFile) {
        item.boundSourceId = track.localFile->id;
    } else if (!track.extensionListingId.isEmpty()) {
        item.boundSourceId = track.extensionListingId;
    }
    return item;
}

qint64 parseSnapshotSavedAt(const QJsonObject &snap)
{
    qint64 savedAt = snap.value(QStringLiteral("savedAt")).toInteger(0);
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(snap.value(QStringLiteral("savedAt")).toDouble(0));
    }
    return savedAt;
}

QString compositeSnapshotKey(const QJsonObject &snap)
{
    return QStringLiteral("%1|%2|%3")
        .arg(snap.value(QStringLiteral("id")).toString(),
             QString::number(parseSnapshotSavedAt(snap)),
             snap.value(QStringLiteral("name")).toString());
}

QString synthesizeSnapshotName(const QJsonObject &snap, const QString &kind, qint64 savedAt, int ordinal)
{
    const QString explicitName = snap.value(QStringLiteral("name")).toString().trimmed();
    if (!explicitName.isEmpty()) return explicitName;

    const QString ts = savedAt > 0
        ? QDateTime::fromSecsSinceEpoch(savedAt).toString(QStringLiteral("yyyy-MM-dd HH:mm"))
        : QString{};
    const QString source = snap.value(QStringLiteral("source")).toString().trimmed();
    if (kind == QLatin1String("radio") || kind == QLatin1String("radio_backlog") || source == QLatin1String("radio")) {
        return ts.isEmpty() ? QStringLiteral("Radio session") : QStringLiteral("Radio session %1").arg(ts);
    }
    if (kind == QLatin1String("previous")) {
        return ts.isEmpty() ? QStringLiteral("Previous queue") : QStringLiteral("Previous queue (%1)").arg(ts);
    }
    return ts.isEmpty()
        ? QStringLiteral("Saved queue #%1").arg(std::max(1, ordinal))
        : QStringLiteral("Saved queue (%1)").arg(ts);
}

QJsonObject normalizeSnapshotEntry(const QJsonObject &snap, const QString &kind, int ordinal = 1)
{
    QString key = snap.value(QStringLiteral("key")).toString();
    const QString id = snap.value(QStringLiteral("id")).toString();
    if (key.isEmpty()) key = id;
    const qint64 savedAt = parseSnapshotSavedAt(snap);
    const int currentIndex = snap.contains(QStringLiteral("index"))
        ? snap.value(QStringLiteral("index")).toInt(-1)
        : snap.value(QStringLiteral("currentIndex")).toInt(-1);
    const QJsonArray tracks = snap.value(QStringLiteral("tracks")).toArray();
    return {
        {QStringLiteral("key"), key},
        {QStringLiteral("id"), id.isEmpty() ? key : id},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("name"), synthesizeSnapshotName(snap, kind, savedAt, ordinal)},
        {QStringLiteral("source"), snap.value(QStringLiteral("source")).toString()},
        {QStringLiteral("source_kind"), snap.value(QStringLiteral("sourceKind")).toString()},
        {QStringLiteral("source_name"), snap.value(QStringLiteral("sourceName")).toString()},
        {QStringLiteral("saved_at"), savedAt},
        {QStringLiteral("current_index"), currentIndex},
        {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
    };
}

bool isFatalCatalogueErrorCode(const QString &code)
{
    return code == QLatin1String("capability_denied")
        || code == QLatin1String("extension_unavailable")
        || code == QLatin1String("route_invalidated")
        || code == QLatin1String("route-invalidated")
        || code == QLatin1String("stale_connection");
}

bool parseSortDescending(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("sort_desc"))) {
        return args.value(QStringLiteral("sort_desc")).toBool(false);
    }
    return args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
}

MusicSort::SortField parseAlbumSortField(const QString &sortKey)
{
    if (sortKey == QLatin1String("title") || sortKey == QLatin1String("album")) {
        return MusicSort::SortField::Title;
    }
    if (sortKey == QLatin1String("year")) {
        return MusicSort::SortField::Year;
    }
    if (sortKey == QLatin1String("date") || sortKey == QLatin1String("added")
        || sortKey == QLatin1String("date_added") || sortKey == QLatin1String("dateadded")) {
        return MusicSort::SortField::DateAdded;
    }
    if (sortKey == QLatin1String("artist") || sortKey == QLatin1String("album_artist")
        || sortKey == QLatin1String("albumartist")) {
        return MusicSort::SortField::AlbumArtist;
    }
    if (sortKey == QLatin1String("rating")) {
        return MusicSort::SortField::Rating;
    }
    if (sortKey == QLatin1String("track_count") || sortKey == QLatin1String("tracks")
        || sortKey == QLatin1String("trackcount")) {
        return MusicSort::SortField::TrackCount;
    }
    return MusicSort::SortField::Year;
}

QString extractFourDigitYear(const QString &dateStr)
{
    const QString trimmed = dateStr.trimmed();
    if (trimmed.size() < 4) return {};
    const QString prefix = trimmed.left(4);
    bool ok = false;
    const int year = prefix.toInt(&ok);
    return (ok && year > 0) ? prefix : QString{};
}

QStringList legacyGroupLabelsForTrack(LibraryReader::Stores &stores, const Track &t, BrowseGroupMode mode)
{
    if (mode == BrowseGroupMode::TrackArtist) {
        const QString name = !t.artistName.trimmed().isEmpty()
            ? t.artistName.trimmed()
            : t.albumArtistName.trimmed();
        return {name.isEmpty() ? QStringLiteral("Unknown artist") : name};
    }
    if (mode == BrowseGroupMode::Year) {
        QString year = extractFourDigitYear(t.originalDate);
        if (year.isEmpty()) year = extractFourDigitYear(t.date);
        return {year.isEmpty() ? QStringLiteral("Unknown year") : year};
    }
    if (mode == BrowseGroupMode::Genre) {
        QStringList raw = stores.library.genresForTrack(t.path);
        if (raw.isEmpty()) {
            raw = stores.library.fullMetadata(t.path).tags.value(QStringLiteral("GENRE"));
        }
        QStringList out;
        QSet<QString> seen;
        for (const QString &g : raw) {
            const QString trimmed = g.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown genre"));
        return out;
    }
    if (mode == BrowseGroupMode::Composer) {
        const auto meta = stores.library.fullMetadata(t.path);
        QStringList out;
        QSet<QString> seen;
        for (const QString &c : meta.tags.value(QStringLiteral("COMPOSER"))) {
            const QString trimmed = c.trimmed();
            const QString folded = trimmed.toLower();
            if (folded.isEmpty() || seen.contains(folded)) continue;
            seen.insert(folded);
            out.push_back(trimmed);
        }
        if (out.isEmpty()) out.push_back(QStringLiteral("Unknown composer"));
        return out;
    }
    const QString aa = !t.albumArtistName.trimmed().isEmpty()
        ? t.albumArtistName.trimmed()
        : t.artistName.trimmed();
    return {aa.isEmpty() ? QStringLiteral("Unknown artist") : aa};
}

bool legacyLabelsMatchGroup(const QStringList &labels, const QString &target)
{
    for (const QString &label : labels) {
        if (QString::compare(label, target, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

void matchBaseAndLiveTracks(const QVector<Track> &basePlaylist,
                            const QVector<Track> &liveQueue,
                            QVector<int> &baseToLive,
                            QVector<int> &liveToBase)
{
    const int baseCount = static_cast<int>(basePlaylist.size());
    const int liveCount = static_cast<int>(liveQueue.size());
    baseToLive.fill(-1, baseCount);
    liveToBase.fill(-1, liveCount);

    QHash<QString, int> baseByOcc;
    baseByOcc.reserve(baseCount);
    for (int i = 0; i < baseCount; ++i) {
        const QString &occ = basePlaylist.at(i).queueOccurrenceId;
        if (!occ.isEmpty() && !baseByOcc.contains(occ)) {
            baseByOcc.insert(occ, i);
        }
    }
    for (int j = 0; j < liveCount; ++j) {
        const QString &occ = liveQueue.at(j).queueOccurrenceId;
        if (occ.isEmpty()) continue;
        const auto it = baseByOcc.constFind(occ);
        if (it != baseByOcc.cend() && baseToLive.at(it.value()) < 0) {
            baseToLive[it.value()] = j;
            liveToBase[j] = it.value();
        }
    }

    QHash<QString, QVector<int>> unmatchedBaseByKey;
    for (int i = 0; i < baseCount; ++i) {
        if (baseToLive.at(i) >= 0) continue;
        unmatchedBaseByKey[queuePlaylistCanonicalKey(basePlaylist.at(i))].push_back(i);
    }
    QHash<QString, int> cursorByKey;
    for (int j = 0; j < liveCount; ++j) {
        if (liveToBase.at(j) >= 0) continue;
        const QString key = queuePlaylistCanonicalKey(liveQueue.at(j));
        const auto it = unmatchedBaseByKey.constFind(key);
        if (it == unmatchedBaseByKey.cend()) continue;
        int &cursor = cursorByKey[key];
        if (cursor < it.value().size()) {
            const int baseIdx = it.value().at(cursor++);
            baseToLive[baseIdx] = j;
            liveToBase[j] = baseIdx;
        }
    }
}

QJsonObject diffTrackSummaryJson(const Track &track, const QString &op = {})
{
    const QString path = TrackJson::publicPath(track.path);
    const QString title = track.title.isEmpty() && !path.isEmpty()
        ? (track.filename.isEmpty() ? QFileInfo(path).completeBaseName() : track.filename)
        : track.title;
    const QString artist = track.artistName.isEmpty() ? track.albumArtistName : track.artistName;
    QJsonObject obj{
        {QStringLiteral("title"), title},
        {QStringLiteral("artist"), artist},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("path"), path},
    };
    if (!op.isEmpty()) {
        obj.insert(QStringLiteral("op"), op);
    }
    return obj;
}

QJsonObject buildQueuePlaylistDiffReply(qint64 playlistId, const QString &coreId, const QString &playlistName,
                                        const QVector<Track> &basePlaylist, const QVector<Track> &liveQueue,
                                        const QSet<QString> &ephemeralIds, int playNextBegin, int playNextEnd,
                                        bool includeEphemeral)
{
    const QueuePlaylistDiffResult diff = computeQueuePlaylistDiff(
        basePlaylist, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral);

    QVector<int> baseToLive;
    QVector<int> liveToBase;
    matchBaseAndLiveTracks(basePlaylist, liveQueue, baseToLive, liveToBase);

    QHash<int, const QueuePlaylistDiffHunk *> removedByBase;
    QHash<int, const QueuePlaylistDiffHunk *> movedByLive;
    QHash<int, const QueuePlaylistDiffHunk *> addedByLive;
    QVector<int> removedBases;
    QJsonArray addedArr;
    QJsonArray removedArr;

    for (const QueuePlaylistDiffHunk &hunk : diff.hunks) {
        switch (hunk.kind) {
        case QueuePlaylistDiffHunk::Kind::Removed:
            removedByBase.insert(hunk.baseIndex, &hunk);
            removedBases.push_back(hunk.baseIndex);
            removedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        case QueuePlaylistDiffHunk::Kind::Moved:
            movedByLive.insert(hunk.liveIndex, &hunk);
            break;
        case QueuePlaylistDiffHunk::Kind::Added:
            addedByLive.insert(hunk.liveIndex, &hunk);
            addedArr.append(diffTrackSummaryJson(hunk.track));
            break;
        }
    }
    std::sort(removedBases.begin(), removedBases.end());

    QJsonArray entriesArr;
    int nextRemovedPos = 0;
    for (int j = 0; j < static_cast<int>(liveQueue.size()); ++j) {
        if (const auto *added = addedByLive.value(j, nullptr)) {
            entriesArr.append(diffTrackSummaryJson(added->track, QStringLiteral("add")));
        } else if (const auto *moved = movedByLive.value(j, nullptr)) {
            entriesArr.append(diffTrackSummaryJson(moved->track, QStringLiteral("move")));
        } else if (liveToBase.at(j) >= 0) {
            const int baseIdx = liveToBase.at(j);
            while (nextRemovedPos < removedBases.size() && removedBases.at(nextRemovedPos) < baseIdx) {
                const int remBase = removedBases.at(nextRemovedPos++);
                if (const auto *rem = removedByBase.value(remBase, nullptr)) {
                    entriesArr.append(diffTrackSummaryJson(rem->track, QStringLiteral("remove")));
                }
            }
            entriesArr.append(diffTrackSummaryJson(liveQueue.at(j), QStringLiteral("keep")));
        }
    }
    while (nextRemovedPos < removedBases.size()) {
        const int remBase = removedBases.at(nextRemovedPos++);
        if (const auto *rem = removedByBase.value(remBase, nullptr)) {
            entriesArr.append(diffTrackSummaryJson(rem->track, QStringLiteral("remove")));
        }
    }

    const bool hasDiff = diff.hasSubstantiveChanges();
    const QString summary = hasDiff ? diff.compactSummary() : QStringLiteral("In sync");

    QJsonObject out{
        {QStringLiteral("playlist_id"), playlistId},
        {QStringLiteral("playlist_name"), playlistName},
        {QStringLiteral("has_diff"), hasDiff},
        {QStringLiteral("added_count"), diff.addedCount},
        {QStringLiteral("removed_count"), diff.removedCount},
        {QStringLiteral("moved_count"), diff.movedCount},
        {QStringLiteral("ephemeral_count"), diff.ephemeralCount},
        {QStringLiteral("reordered"), diff.movedCount > 0},
        {QStringLiteral("summary"), summary},
        {QStringLiteral("added"), addedArr},
        {QStringLiteral("removed"), removedArr},
        {QStringLiteral("entries"), entriesArr},
    };
    if (!coreId.isEmpty()) {
        out.insert(QStringLiteral("core_id"), coreId);
    }
    return out;
}

} // namespace

RuntimeIpcV2::RuntimeIpcV2(AppCore &core, QObject *parent)
    : QObject(parent)
    , m_core(core)
{
}

RuntimeIpcV2::~RuntimeIpcV2()
{
    m_shuttingDown = true;
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    if (m_searchWorker != nullptr) {
        m_searchWorker->supersedeBuild();
    }
    if (m_searchThread != nullptr && m_searchThread->isRunning()) {
        m_searchThread->setParent(nullptr);
        connect(m_searchThread, &QThread::finished, m_searchThread, &QObject::deleteLater);
        m_searchThread->requestInterruption();
        m_searchThread->quit();
    }
    if (m_artworkCache != nullptr) {
        m_artworkCache->beginShutdown();
    }
    if (m_libraryReader != nullptr) {
        m_libraryReader->stop();
    }
}

QJsonArray RuntimeIpcV2::v2Capabilities()
{
    return {
        QStringLiteral("library"),
        QStringLiteral("search"),
        QStringLiteral("artwork"),
        QStringLiteral("playlists"),
        QStringLiteral("files"),
        QStringLiteral("history"),
        QStringLiteral("scrobble"),
        QStringLiteral("ratings"),
        QStringLiteral("extensions-catalogue"),
        QStringLiteral("extensions-signin"),
        QStringLiteral("extensions-vault"),
        QStringLiteral("radio"),
        QStringLiteral("timebase"),
    };
}

QString RuntimeIpcV2::artworkKeyForTrack(const Track &track)
{
    if (track.hasServiceSource() || !track.extensionArtworkRef.isEmpty() || !track.extensionArtworkSha256.isEmpty()) {
        QString extId;
        if (const auto media = MediaRef::fromUri(track.path)) {
            extId = media->extensionId;
        } else if (track.extensionListing) {
            extId = track.extensionListing->ownerExtension;
        }
        if (!track.extensionArtworkSha256.isEmpty() || !track.extensionArtworkRef.isEmpty()) {
            return QStringLiteral("ext:") + hashHexShort(
                extId + QLatin1Char('|') + track.extensionConnectionId + QLatin1Char('|')
                + track.extensionArtworkRef + QLatin1Char('|') + track.extensionArtworkSha256);
        }
        return {};
    }
    const QString path = TrackJson::publicPath(track.path);
    const QString dir = !track.parentDir.isEmpty()
        ? track.parentDir
        : (!path.isEmpty() ? QFileInfo(path).absolutePath() : QString{});
    if (!dir.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(dir);
    }
    if (!path.isEmpty()) {
        return QStringLiteral("local:") + hashHexShort(path);
    }
    return {};
}

QString RuntimeIpcV2::artworkTokenForAlbum(const QString &representativeDir, const QString &representativePath,
                                           const QString &selectionKey)
{
    if (!representativeDir.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativeDir);
    if (!representativePath.isEmpty()) return QStringLiteral("local:") + hashHexShort(representativePath);
    if (!selectionKey.isEmpty()) return QStringLiteral("album:") + hashHexShort(selectionKey);
    return {};
}

QJsonObject RuntimeIpcV2::trackToJson(const Track &track, int index, const TrackJsonContext *ctx)
{
    const QString path = TrackJson::publicPath(track.path);
    const bool isService = track.hasServiceSource() || isExtensionMedia(path);
    QString extId;
    if (const auto media = MediaRef::fromUri(track.path)) {
        extId = media->extensionId;
    } else if (track.extensionListing && !track.extensionListing->ownerExtension.isEmpty()) {
        extId = track.extensionListing->ownerExtension;
    }

    QString parentDir;
    if (!isService) {
        parentDir = !track.parentDir.isEmpty()
            ? track.parentDir
            : (!path.isEmpty() ? QFileInfo(path).absolutePath() : QString{});
    }

    QJsonValue preference = QJsonValue::Null;
    if (ctx && ctx->preferences) {
        const auto it = ctx->preferences->constFind(track.path);
        if (it != ctx->preferences->cend()
            && (*it == QLatin1String("like") || *it == QLatin1String("dislike"))) {
            preference = *it;
        }
    }
    if (preference.isNull()
        && (track.extensionLikeStatus == QLatin1String("like")
            || track.extensionLikeStatus == QLatin1String("dislike"))) {
        preference = track.extensionLikeStatus;
    }

    const int userRating = (track.hasUserRating && track.effectiveRating0To100 >= 0)
        ? track.effectiveRating0To100
        : Rating::unset;

    const QString artworkKey = artworkKeyForTrack(track);
    QJsonObject json{
        // Backwards-compatible v1 keys.
        {QStringLiteral("path"), path},
        {QStringLiteral("title"), track.title.isEmpty() && !path.isEmpty() ? track.filename : track.title},
        {QStringLiteral("artist"), track.artistName},
        {QStringLiteral("album"), track.albumTitle},
        {QStringLiteral("duration"), std::round(static_cast<double>(track.durationMs) / 10.0) / 100.0},
        // Core v2 keys always present.
        {QStringLiteral("duration_ms"), track.durationMs},
    };
    if (!track.albumArtistName.isEmpty()) json.insert(QStringLiteral("album_artist"), track.albumArtistName);
    if (track.trackNumber > 0) json.insert(QStringLiteral("track_number"), track.trackNumber);
    if (track.discNumber > 0) json.insert(QStringLiteral("disc_number"), track.discNumber);
    if (!track.date.isEmpty()) json.insert(QStringLiteral("date"), track.date);
    if (!track.codec.isEmpty()) json.insert(QStringLiteral("codec"), track.codec);
    if (track.sampleRateHz > 0) json.insert(QStringLiteral("sample_rate_hz"), track.sampleRateHz);
    if (track.bitrateKbps > 0) json.insert(QStringLiteral("bitrate_kbps"), track.bitrateKbps);
    if (track.bitDepth > 0) json.insert(QStringLiteral("bit_depth"), track.bitDepth);
    if (track.hasUserRating) json.insert(QStringLiteral("has_user_rating"), true);
    if (userRating >= 0) json.insert(QStringLiteral("user_rating"), userRating);
    if (track.effectiveRating0To100 >= 0) json.insert(QStringLiteral("effective_rating"), track.effectiveRating0To100);
    if (!preference.isNull()) json.insert(QStringLiteral("preference"), preference);
    if (ctx && ctx->radioPickPaths && ctx->radioPickPaths->contains(track.path)) {
        json.insert(QStringLiteral("is_radio_pick"), true);
    }
    if (ctx && ctx->neverRadioPaths && ctx->neverRadioPaths->contains(track.path)) {
        json.insert(QStringLiteral("never_radio"), true);
    }
    if (ctx && ctx->noLearnPaths && ctx->noLearnPaths->contains(track.path)) {
        json.insert(QStringLiteral("no_learn"), true);
    }
    if (!parentDir.isEmpty()) json.insert(QStringLiteral("parent_dir"), parentDir);
    if (!extId.isEmpty()) json.insert(QStringLiteral("extension_id"), extId);
    if (!track.extensionConnectionId.isEmpty()) {
        json.insert(QStringLiteral("extension_connection_id"), track.extensionConnectionId);
    }
    if (!track.extensionArtworkRef.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_ref"), track.extensionArtworkRef);
    }
    if (!track.extensionArtworkSha256.isEmpty()) {
        json.insert(QStringLiteral("extension_artwork_sha256"), track.extensionArtworkSha256);
    }
    if (!track.extensionAlbumKey.isEmpty()) {
        json.insert(QStringLiteral("extension_album_key"), track.extensionAlbumKey);
    }
    if (!artworkKey.isEmpty()) json.insert(QStringLiteral("artwork_key"), artworkKey);
    const auto portable = TrackJson::portable(track);
    if (!portable.isEmpty()) json.insert(QStringLiteral("portable"), portable);
    if (!track.queueOccurrenceId.isEmpty()) {
        json.insert(QStringLiteral("occurrence_id"), track.queueOccurrenceId);
    }
    if (index >= 0) {
        json.insert(QStringLiteral("index"), index);
    }
    if (track.effectiveRating0To100 >= 0) {
        json.insert(QStringLiteral("rating"), track.effectiveRating0To100);
    }
    return json;
}

QJsonObject RuntimeIpcV2::serializeTrack(const Track &track, int index) const
{
    TrackJsonContext ctx;
    ctx.radioPickPaths = &m_core.m_radioPickPaths;
    return trackToJson(track, index, &ctx);
}

void RuntimeIpcV2::wireSignals()
{
    if (m_signalsWired) return;
    m_signalsWired = true;

    if (m_core.m_ipc != nullptr) {
        connect(m_core.m_ipc, &IpcServer::clientDisconnected, this, &RuntimeIpcV2::onClientDisconnected);
    }
    if (m_core.m_scanService != nullptr) {
        connect(m_core.m_scanService, &ScanService::busyChanged, this, [this](bool busy) {
            if (!busy) m_lastScanProgress.reset();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_busy"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("running"), busy},
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
            });
        });
        connect(m_core.m_scanService, &ScanService::progress, this, [this](ScanProgress value) {
            m_lastScanProgress = value;
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_progress"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_progress"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("total"), value.total},
                    {QStringLiteral("processed"), value.processed},
                    {QStringLiteral("remaining"), value.remaining},
                    {QStringLiteral("phase"), value.phase},
                    {QStringLiteral("background"), value.background},
                }},
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
            });
        });
        connect(m_core.m_scanService, &ScanService::finished, this, [this](ScanOutcome value) {
            m_lastScanOutcome = value;
            m_lastScanProgress.reset();
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("scan_finished"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("scan_outcome"), QJsonObject{
                    {QStringLiteral("enumerated"), value.enumerated},
                    {QStringLiteral("indexed"), value.indexed},
                    {QStringLiteral("skipped"), value.skipped},
                    {QStringLiteral("canceled"), value.canceled},
                    {QStringLiteral("background"), value.background},
                    {QStringLiteral("error"), value.error},
                }},
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
            });
        });
        connect(m_core.m_scanService, &ScanService::libraryChanged, this, &RuntimeIpcV2::notifyLibraryChanged);
        connect(m_core.m_scanService, &ScanService::playlistsChanged, this, &RuntimeIpcV2::notifyPlaylistsChanged);
    }
    if (m_core.m_analysisService != nullptr) {
        connect(m_core.m_analysisService, &AnalysisService::statusChanged, this, [this](const AnalysisStatus &) {
            publishDomainEvent(QStringLiteral("library"),
                               {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
                {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
            });
        });
    }
    if (m_core.m_ratingSyncService != nullptr) {
        connect(m_core.m_ratingSyncService, &RatingSyncService::ratingChanged, this,
                [this](const QString &path, int effectiveRating, bool) {
                    notifyRatingChanged(path, effectiveRating);
                });
        connect(m_core.m_ratingSyncService, &RatingSyncService::albumRatingChanged, this, [this] {
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
        });
    }
    if (m_core.m_queueSession != nullptr) {
        connect(m_core.m_queueSession, &QueueSession::snapshotsChanged, this, [this] {
            ++m_playlistsRevision;
            publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("queue_snapshots")});
        });
        connect(m_core.m_queueSession, &QueueSession::playlistItemsChanged, this, &RuntimeIpcV2::notifyPlaylistsChanged);
        connect(m_core.m_queueSession, &QueueSession::sourceChanged, this, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("queue_source")});
            }
        });
    }
    if (m_core.m_extensions != nullptr) {
        connect(m_core.m_extensions, &ExtensionHost::catalogueUpdated, this, &RuntimeIpcV2::onCatalogueUpdated);
        connect(m_core.m_extensions, &ExtensionHost::extensionsChanged, this, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("extensions")});
        });
        connect(m_core.m_extensions, &ExtensionHost::signInChanged, this, [this](const QString &extensionId) {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("signin")},
                               {{QStringLiteral("extension_id"), extensionId}});
        });
        connect(m_core.m_extensions, &ExtensionHost::secretVaultChanged, this, [this] {
            publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
        });
        connect(m_core.m_extensions, &ExtensionHost::serviceRoutingChanged, this,
                [this](std::shared_ptr<const ServiceRoutingTable> routing) {
                    if (m_libraryReader != nullptr) {
                        m_libraryReader->setServiceRouting(std::move(routing));
                    }
                    publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("service_routing")});
                });
    }
    if (m_core.m_player != nullptr) {
        connect(m_core.m_player, &PlayerCore::radioActiveChanged, this, [this](bool active) {
            publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_active")},
                               {{QStringLiteral("active"), active}});
        });
        connect(m_core.m_player, &PlayerCore::stopAfterChanged, this, [this] {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("stop_after")});
            }
        });
        connect(m_core.m_player, &PlayerCore::libraryShufflePercentChanged, this, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("library_shuffle_percent")});
            }
        });
        connect(m_core.m_player, &PlayerCore::radioShufflePercentChanged, this, [this](int) {
            if (!m_core.m_inIpcCommand) {
                ++m_core.m_ipcEffectWatermark;
                m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("radio_shuffle_percent")});
            }
        });
        connect(m_core.m_player, &PlayerCore::timebaseChanged, this,
                [this](const muzaiten::TimebaseSnapshot &tb) {
                    if (m_lastPublishedTimebase && *m_lastPublishedTimebase == tb) return;
                    m_lastPublishedTimebase = tb;
                    if (!m_core.m_inIpcCommand) {
                        ++m_core.m_ipcEffectWatermark;
                        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("timebase")});
                    }
                });
    }
    connect(&m_core, &AppCore::radioLoadingChanged, this, [this](bool loading) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("radio_loading")},
                           {{QStringLiteral("loading"), loading}});
    });
    connect(&m_core, &AppCore::dynamicQueueStateChanged, this, [this] {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("dynamic_queue")}, {
            {QStringLiteral("dynamic_queue_has_more"), m_core.dynamicQueueHasMore()},
            {QStringLiteral("dynamic_queue_loading"), m_core.dynamicQueueLoading()},
            {QStringLiteral("dynamic_queue_generated"), m_core.dynamicQueueIsGenerated()},
            {QStringLiteral("status"), m_core.ipcStatus()},
        });
    });
    connect(&m_core, &AppCore::featureIndexMaintenanceFinished, this, [this] {
        publishDomainEvent(QStringLiteral("library"),
                           {QStringLiteral("analysis"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    connect(&m_core, &AppCore::queueAutoplayChanged, this, [this](bool) {
        if (!m_core.m_inIpcCommand) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(QStringLiteral("queue"), {QStringLiteral("autoplay")});
        }
    });
    connect(&m_core, &AppCore::backfillStatusChanged, this, [this] {
        publishDomainEvent(QStringLiteral("scrobble"),
                           {QStringLiteral("backfill"), QStringLiteral("active_jobs")}, {
            {QStringLiteral("active_jobs"), m_core.ipcActiveJobsJson()},
        });
    });
    connect(&m_core, &AppCore::scrobbleCredentialsChanged, this, [this](const QString &id) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("credentials")},
                           {{QStringLiteral("destination_id"), id}});
    });
    connect(&m_core, &AppCore::scrobbleDestinationDisabled, this, [this](const QString &id, const QString &) {
        publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("destination_disabled")},
                           {{QStringLiteral("destination_id"), id}});
    });

    onCoreCatalogueBound();
}

void RuntimeIpcV2::onCoreCatalogueBound()
{
    // DomainCoordinator holds a single observer slot per change category;
    // RuntimeHost owns those slots and forwards Core notifications to AppCore.
}

void RuntimeIpcV2::notifyCoreRatingsChanged()
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("ratings")});
}

void RuntimeIpcV2::beginShutdown(std::function<void()> done)
{
    if (m_shuttingDown) {
        if (done) done();
        return;
    }
    m_shuttingDown = true;
    cancelAllSignIns();
    closeAllCatalogueRoutes();
    m_pendingSearchQueries.clear();
    m_pendingArtwork.clear();
    m_pendingExtensionArtwork.clear();
    m_pendingArtworkUsageReplies.clear();

    struct Drain {
        int pending = 1;
        std::function<void()> done;
    };
    auto drain = std::make_shared<Drain>();
    drain->done = std::move(done);
    const auto arrived = [drain] {
        if (--drain->pending == 0 && drain->done) {
            drain->done();
        }
    };

    if (m_libraryReader != nullptr) {
        ++drain->pending;
        connect(m_libraryReader, &LibraryReader::stopped, this, arrived, Qt::SingleShotConnection);
        m_libraryReader->stop();
    }
    if (m_artworkCache != nullptr) {
        ++drain->pending;
        connect(m_artworkCache, &ArtworkCache::stopped, this, arrived, Qt::SingleShotConnection);
        m_artworkCache->beginShutdown();
    }
    if (m_searchThread != nullptr && m_searchThread->isRunning()) {
        ++drain->pending;
        if (m_searchWorker != nullptr) {
            m_searchWorker->supersedeBuild();
        }
        QThread *thread = m_searchThread;
        m_searchThread = nullptr;
        m_searchWorker = nullptr;
        connect(thread, &QThread::finished, this, [thread, arrived] {
            thread->wait();
            thread->deleteLater();
            arrived();
        }, Qt::SingleShotConnection);
        thread->requestInterruption();
        thread->quit();
    }
    arrived();
}

LibraryReader *RuntimeIpcV2::ensureLibraryReader()
{
    if (m_libraryReader != nullptr) return m_libraryReader;
    LibraryReader::Paths paths;
    paths.library = m_core.m_stores.library(false);
    paths.playlists = m_core.m_selectedHistory ? StoreFile{} : m_core.m_stores.playlists(false);
    paths.history = m_core.legacyHistoryFile();
    paths.features = m_core.featuresPath();
    paths.selectedHistory = m_core.m_selectedHistory;
    paths.delivery = m_core.m_deliveryPath;
    auto catalogue = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    m_libraryReader = new LibraryReader(std::move(paths), std::move(catalogue), this);
    m_libraryReader->setServiceRouting(m_core.serviceRouting());
    return m_libraryReader;
}

Search::SearchWorker *RuntimeIpcV2::ensureSearchWorker()
{
    if (m_searchWorker != nullptr) return m_searchWorker;
    auto corePath = m_core.m_selectedHistory
        ? std::make_shared<muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath())
        : std::shared_ptr<const muzaiten::domain::CorePath>{};
    m_searchThread = new QThread(this);
    m_searchWorker = new Search::SearchWorker(m_core.m_stores.library(false), nullptr, {}, std::move(corePath));
    m_searchWorker->moveToThread(m_searchThread);
    connect(m_searchThread, &QThread::finished, m_searchWorker, &QObject::deleteLater);

    connect(m_searchWorker, &Search::SearchWorker::indexGrew, this, [this](int count) {
        m_indexedTracks = count;
        if (m_searchState == SearchIndexState::Cold) m_searchState = SearchIndexState::Loading;
    });
    connect(m_searchWorker, &Search::SearchWorker::indexLoaded, this, [this](int count) {
        m_indexedTracks = count;
        m_searchState = SearchIndexState::Ready;
        m_searchLastError.clear();
        flushPendingSearchRequests();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_loaded")}, {
            {QStringLiteral("index_state"), searchIndexStateName()},
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });
    connect(m_searchWorker, &Search::SearchWorker::indexRefreshing, this, [this] {
        m_searchState = SearchIndexState::Refreshing;
    });
    connect(m_searchWorker, &Search::SearchWorker::indexRefreshed, this, [this](int count) {
        m_indexedTracks = count;
        m_searchState = SearchIndexState::Ready;
        m_searchLastError.clear();
        flushPendingSearchRequests();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("index_refreshed")}, {
            {QStringLiteral("index_state"), searchIndexStateName()},
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });
    connect(m_searchWorker, &Search::SearchWorker::indexError, this, [this](const QString &err) {
        m_searchLastError = err;
        m_searchState = SearchIndexState::Error;
        flushPendingSearchRequests();
    });
    connect(m_searchWorker, &Search::SearchWorker::ratingsUpdated, this, [this] {
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ratings_updated")}, {
            {QStringLiteral("indexed_tracks"), m_indexedTracks},
        });
    });

    m_searchState = SearchIndexState::Loading;
    m_searchThread->start();
    QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
    return m_searchWorker;
}

ArtworkCache *RuntimeIpcV2::ensureArtworkCache()
{
    if (m_artworkCache != nullptr) return m_artworkCache;
    const QString cacheDir = AppPaths::cacheDir(m_core.m_stores.profile(), true);
    const QString dbPath = cacheDir + QStringLiteral("/artwork.sqlite");
    m_artworkCache = new ArtworkCache(dbPath, this);
    connect(m_artworkCache, &ArtworkCache::artworkPngReady, this, &RuntimeIpcV2::onArtworkPngReady);
    connect(m_artworkCache, &ArtworkCache::artworkPngMissing, this, &RuntimeIpcV2::onArtworkPngMissing);
    connect(m_artworkCache, &ArtworkCache::extensionRenditionPngReady, this, &RuntimeIpcV2::onExtensionRenditionPngReady);
    connect(m_artworkCache, &ArtworkCache::usageChanged, this, &RuntimeIpcV2::onArtworkUsageChanged);

    ArtworkBudgetInputs inputs;
    if (m_core.m_state != nullptr) {
        inputs.userBudgetBytes = std::max<qint64>(
            0, m_core.m_state->setting(QStringLiteral("artwork.cacheBudgetBytes")).toLongLong());
    }
    m_artworkCache->setBudgetInputs(inputs);
    return m_artworkCache;
}

QString RuntimeIpcV2::searchIndexStateName() const
{
    switch (m_searchState) {
    case SearchIndexState::Cold: return QStringLiteral("cold");
    case SearchIndexState::Loading: return QStringLiteral("loading");
    case SearchIndexState::Ready: return QStringLiteral("ready");
    case SearchIndexState::Refreshing: return QStringLiteral("refreshing");
    case SearchIndexState::Error: return QStringLiteral("error");
    }
    return QStringLiteral("cold");
}

void RuntimeIpcV2::notifyLibraryChanged()
{
    ++m_libraryRevision;
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    ++m_artworkGeneration;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        QMetaObject::invokeMethod(m_searchWorker, &Search::SearchWorker::buildIndex, Qt::QueuedConnection);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("library")}, {
        {QStringLiteral("library_revision"), static_cast<qint64>(m_libraryRevision)},
    });
    publishArtworkUpdatedEvent({}, {}, /*invalidated=*/true);
}

void RuntimeIpcV2::notifyCurrentTrackChanged(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    m_lastPublishedDurationMs = track.durationMs > 0 ? track.durationMs : -1;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("artwork"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyCurrentTrackUpdated(const Track &track)
{
    const QString id = artworkKeyForTrack(track);
    if (id != m_currentArtworkTrackIdentity) {
        m_currentArtworkTrackIdentity = id;
        m_currentArtworkKey = id;
        m_currentArtworkPath.clear();
    }
    if (track.durationMs > 0) {
        m_lastPublishedDurationMs = track.durationMs;
    }
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {
            QStringLiteral("current_track"),
            QStringLiteral("duration"),
        });
    }
}

void RuntimeIpcV2::notifyDurationChanged(qint64 durationMs)
{
    if (durationMs <= 0) return;
    if (m_lastPublishedDurationMs >= 0 && std::abs(durationMs - m_lastPublishedDurationMs) < 50) {
        return;
    }
    m_lastPublishedDurationMs = durationMs;
    if (!m_core.m_inIpcCommand && m_core.m_ipc != nullptr) {
        ++m_core.m_ipcEffectWatermark;
        m_core.publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("duration")});
    }
}

void RuntimeIpcV2::notifyPlaylistsChanged()
{
    ++m_playlistsRevision;
    publishDomainEvent(QStringLiteral("playlists"), {QStringLiteral("playlists")}, {
        {QStringLiteral("playlists_revision"), static_cast<qint64>(m_playlistsRevision)},
    });
}

void RuntimeIpcV2::notifyRatingChanged(const QString &path, int effectiveRating, const QString &recordingSubject)
{
    ++m_libraryRevision;
    if (m_searchWorker != nullptr && !m_shuttingDown) {
        QMetaObject::invokeMethod(m_searchWorker, [w = m_searchWorker, path, effectiveRating, recordingSubject] {
            w->updateTrackRating(path, effectiveRating, recordingSubject, /*persistCache=*/true);
        }, Qt::QueuedConnection);
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("rating")}, {
        {QStringLiteral("path"), TrackJson::publicPath(path)},
        {QStringLiteral("effective_rating"), effectiveRating},
    });
}

QString RuntimeIpcV2::currentArtworkKey() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return liveId;
        }
    }
    if (!m_currentArtworkKey.isEmpty()) return m_currentArtworkKey;
    if (m_core.m_player != nullptr) {
        return artworkKeyForTrack(m_core.m_player->currentTrack());
    }
    return {};
}

QString RuntimeIpcV2::currentArtworkPath() const
{
    if (m_core.m_player != nullptr) {
        const QString liveId = artworkKeyForTrack(m_core.m_player->currentTrack());
        if (liveId != m_currentArtworkTrackIdentity) {
            return {};
        }
    }
    if (!m_currentArtworkPath.isEmpty() && QFileInfo::exists(m_currentArtworkPath)) {
        return m_currentArtworkPath;
    }
    return {};
}

void RuntimeIpcV2::publishDomainEvent(const QString &domain, const QStringList &changedKeys, const QJsonObject &extra)
{
    if (m_shuttingDown || m_core.m_ipc == nullptr) return;
    ++m_core.m_ipcEffectWatermark;
    QJsonObject payload = extra;
    payload.insert(QStringLiteral("type"), QStringLiteral("delta"));
    payload.insert(QStringLiteral("domain"), domain);
    payload.insert(QStringLiteral("revision"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_core.m_ipcEffectWatermark));
    payload.insert(QStringLiteral("changed_keys"), QJsonArray::fromStringList(changedKeys));
    m_core.m_ipc->publishEvent(domain, m_core.m_ipcEffectWatermark, payload);
}

std::optional<QJsonObject> RuntimeIpcV2::dispatch(const QString &command, const QJsonObject &args,
                                                  const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);

    // Library
    if (command == QLatin1String("library-artists")) return handleLibraryArtists(args);
    if (command == QLatin1String("library-albums")) return handleLibraryAlbums(args);
    if (command == QLatin1String("library-tracks")) return handleLibraryTracks(args);
    if (command == QLatin1String("library-track-details")) return handleLibraryTrackDetails(args);
    if (command == QLatin1String("library-roots-list")) return handleLibraryRootsList();
    if (command == QLatin1String("library-scan-start")) return handleLibraryScanStart(args);
    if (command == QLatin1String("library-scan-status")) return handleLibraryScanStatus();
    if (command == QLatin1String("library-scan-cancel")) return handleLibraryScanCancel();

    // Search
    if (command == QLatin1String("search-query")) return handleSearchQuery(args, /*legacyShape=*/false);
    if (command == QLatin1String("search")) return handleSearchQuery(args, /*legacyShape=*/true);
    if (command == QLatin1String("search-status")) return handleSearchStatus();
    if (command == QLatin1String("search-rebuild")) return handleSearchRebuild();

    // Artwork
    if (command == QLatin1String("artwork-resolve")) return handleArtworkResolve(args);
    if (command == QLatin1String("artwork-cache-status")) return handleArtworkCacheStatus();
    if (command == QLatin1String("artwork-cache-set-budget")) return handleArtworkCacheSetBudget(args);
    if (command == QLatin1String("artwork-cache-clear")) return handleArtworkCacheClear();

    // Queue & Transport extras
    if (command == QLatin1String("queue-play-next")) return handleQueuePlayNext(args, effectiveActor);
    if (command == QLatin1String("queue-deduplicate")) return handleQueueDeduplicate(effectiveActor);
    if (command == QLatin1String("queue-collapse-play-next")) return handleQueueCollapsePlayNext();
    if (command == QLatin1String("queue-set-autoplay")) return handleQueueSetAutoplay(args);
    if (command == QLatin1String("queue-set-live-mirror")) return handleQueueSetLiveMirror(args);
    if (command == QLatin1String("queue-load-more")) return handleQueueLoadMore();
    if (command == QLatin1String("queue-playlist-diff")) return handleQueuePlaylistDiff(args);
    if (command == QLatin1String("queue-playlist-sync")) return handleQueuePlaylistSync(args, effectiveActor);
    if (command == QLatin1String("stop-after-set")) return handleStopAfterSet(args);
    if (command == QLatin1String("shuffle-percent")) return handleShufflePercent(args);

    // Playlists & Auto-saved Queue Snapshots
    if (command == QLatin1String("playlists-list")) return handlePlaylistsList();
    if (command == QLatin1String("playlist-tracks")) return handlePlaylistTracks(args);
    if (command == QLatin1String("playlist-create")) return handlePlaylistCreate(args);
    if (command == QLatin1String("playlist-rename")) return handlePlaylistRename(args);
    if (command == QLatin1String("playlist-delete")) return handlePlaylistDelete(args);
    if (command == QLatin1String("playlist-add-items")) return handlePlaylistAddItems(args);
    if (command == QLatin1String("playlist-remove-items")) return handlePlaylistRemoveItems(args);
    if (command == QLatin1String("playlist-reorder-items")) return handlePlaylistReorderItems(args);
    if (command == QLatin1String("playlist-play")) return handlePlaylistPlayOrEnqueue(args, /*play=*/true, effectiveActor);
    if (command == QLatin1String("playlist-enqueue")) return handlePlaylistPlayOrEnqueue(args, /*play=*/false, effectiveActor);
    if (command == QLatin1String("queue-snapshots-list")) return handleQueueSnapshotsList();
    if (command == QLatin1String("queue-snapshot-tracks")) return handleQueueSnapshotTracks(args);
    if (command == QLatin1String("queue-snapshot-restore")) return handleQueueSnapshotRestore(args);
    if (command == QLatin1String("queue-snapshot-save-as")) return handleQueueSnapshotSaveAs(args);
    if (command == QLatin1String("queue-snapshots-remove")) return handleQueueSnapshotsRemove(args);

    // Files
    if (command == QLatin1String("files-roots")) return handleFilesRoots();
    if (command == QLatin1String("files-list")) return handleFilesList(args);
    if (command == QLatin1String("files-import-directory")) return handleFilesImportDirectory(args);

    // History & Scrobblers
    if (command == QLatin1String("history-list")) return handleHistoryList(args);
    if (command == QLatin1String("history-stats")) return handleHistoryStats();
    if (command == QLatin1String("scrobblers-status")) return handleScrobblersStatus();
    if (command == QLatin1String("scrobblers-set-offline")) return handleScrobblersSetOffline(args);

    // Rating / Flags
    if (command == QLatin1String("rate-album")) return handleRateAlbum(args);
    if (command == QLatin1String("track-flags-get")) return handleTrackFlagsGet(args);
    if (command == QLatin1String("track-flags-set")) return handleTrackFlagsSet(args);

    // Extensions Catalogue
    if (command == QLatin1String("extension-catalogue-open")) return handleExtensionCatalogueOpen(args);
    if (command == QLatin1String("extension-catalogue-browse")) return handleExtensionCatalogueBrowse(args);
    if (command == QLatin1String("extension-catalogue-search")) return handleExtensionCatalogueSearch(args);
    if (command == QLatin1String("extension-catalogue-detail")) return handleExtensionCatalogueDetail(args);
    if (command == QLatin1String("extension-catalogue-close")) return handleExtensionCatalogueClose(args);
    if (command == QLatin1String("extension-catalogue-action")) return handleExtensionCatalogueAction(args);
    if (command == QLatin1String("extension-catalogue-direct-action")) return handleExtensionCatalogueDirectAction(args);
    if (command == QLatin1String("extension-accounts-list")) return handleExtensionAccountsList(args);
    if (command == QLatin1String("extension-account-switch")) return handleExtensionAccountSwitch(args);

    // Extension Sign-In & Secret Vault
    if (command == QLatin1String("extension-signin-begin")) return handleExtensionSignInBegin(args);
    if (command == QLatin1String("extension-signin-view")) return handleExtensionSignInView(args);
    if (command == QLatin1String("extension-signin-answer")) return handleExtensionSignInAnswer(args);
    if (command == QLatin1String("extension-signin-launch")) return handleExtensionSignInLaunch(args);
    if (command == QLatin1String("extension-signin-cancel")) return handleExtensionSignInCancel(args);
    if (command == QLatin1String("extension-vault-status")) return handleExtensionVaultStatus();
    if (command == QLatin1String("extension-vault-select-backend")) return handleExtensionVaultSelectBackend(args);
    if (command == QLatin1String("extension-vault-open")) return handleExtensionVaultOpen(args);
    if (command == QLatin1String("extension-vault-lock")) return handleExtensionVaultLock();

    // Radio
    if (command == QLatin1String("radio-status")) return handleRadioStatus();
    if (command == QLatin1String("radio-toggle")) return handleRadioToggle(args);
    if (command == QLatin1String("radio-refresh")) return handleRadioRefresh(args);
    if (command == QLatin1String("radio-config-set")) return handleRadioConfigSet(args);

    return std::nullopt;
}

// ============================================================================
// 1. Library
// ============================================================================

QJsonObject RuntimeIpcV2::handleLibraryArtists(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, sortKey, descending, offset, limit](QVector<Artist> artists) mutable {
        if (!filter.isEmpty()) {
            QVector<Artist> matched;
            matched.reserve(artists.size());
            for (const Artist &a : artists) {
                if (a.name.contains(filter, Qt::CaseInsensitive)
                    || a.sortName.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(a);
                }
            }
            artists = std::move(matched);
        }

        const bool sortByCount = sortKey == QLatin1String("album_count");
        std::stable_sort(artists.begin(), artists.end(), [sortByCount, descending](const Artist &a, const Artist &b) {
            if (sortByCount && a.albumCount != b.albumCount) {
                return descending ? (a.albumCount > b.albumCount) : (a.albumCount < b.albumCount);
            }
            const QString &ka = a.sortName.isEmpty() ? a.name : a.sortName;
            const QString &kb = b.sortName.isEmpty() ? b.name : b.sortName;
            const int cmp = QString::localeAwareCompare(ka, kb);
            if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
            return a.selectionKey() < b.selectionKey();
        });

        const int total = static_cast<int>(artists.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            const Artist &a = artists.at(i);
            arr.append(QJsonObject{
                {QStringLiteral("id"), a.id},
                {QStringLiteral("selection_key"), a.selectionKey()},
                {QStringLiteral("name"), a.name},
                {QStringLiteral("sort_name"), a.sortName},
                {QStringLiteral("album_count"), a.albumCount},
            });
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("artists"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Artists;
        query.groupMode = mode;
        query.showPlaceholders = false;
        reader->localCatalogue(ctx, 1, std::move(query),
            [ctx, finish = std::move(finish), sharedReply](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                finish(std::move(res.value->artists));
            });
        return {};
    }

    reader->read(ctx, 1,
        [mode](LibraryReader::Stores &stores) -> QVector<Artist> {
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                return stores.library.albumArtists();
            }
            // Group legacy library tracks by track_artist, genre, year, or composer.
            QHash<QString, QString> displayByFolded;
            QHash<QString, QSet<QString>> albumsByFolded;
            for (const Track &t : stores.library.allTracks()) {
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
                for (const QString &label : legacyGroupLabelsForTrack(stores, t, mode)) {
                    const QString folded = label.toLower();
                    if (!displayByFolded.contains(folded)) {
                        displayByFolded.insert(folded, label);
                    }
                    albumsByFolded[folded].insert(albumKey);
                }
            }
            QVector<Artist> out;
            out.reserve(albumsByFolded.size());
            for (auto it = albumsByFolded.cbegin(); it != albumsByFolded.cend(); ++it) {
                Artist a;
                a.name = displayByFolded.value(it.key());
                a.albumCount = static_cast<int>(it.value().size());
                out.push_back(std::move(a));
            }
            return out;
        },
        [ctx, finish = std::move(finish), sharedReply](Async::Result<QVector<Artist>> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryAlbums(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const bool reverseGroups = args.value(QStringLiteral("reverse_groups")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    const MusicSort::SortField field = parseAlbumSortField(sortKey);

    struct AlbumRow {
        Album album;
        QString representativePath;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, field, descending, reverseGroups, offset, limit](
                      QVector<AlbumRow> rows) mutable {
        if (!filter.isEmpty()) {
            QVector<AlbumRow> matched;
            matched.reserve(rows.size());
            for (auto &row : rows) {
                if (row.album.title.contains(filter, Qt::CaseInsensitive)
                    || row.album.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || row.album.date.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(std::move(row));
                }
            }
            rows = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Album>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, reverseGroups);
        std::stable_sort(rows.begin(), rows.end(), [&cmp](const AlbumRow &a, const AlbumRow &b) {
            return cmp(a.album, b.album);
        });

        const int total = static_cast<int>(rows.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(albumToJson(rows.at(i).album, rows.at(i).representativePath));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("albums"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Albums;
        query.artist = artist;
        query.groupMode = mode;
        query.showPlaceholders = false;
        query.allArtists = artist.isEmpty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        query.reverseGroups = reverseGroups;
        reader->localCatalogue(ctx, 1, std::move(query),
            [this, ctx, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const auto &albums = res.value->albums;
                    const auto &repPaths = res.value->albumRepresentativePaths;
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(albums.size());
                    QJsonArray arr;
                    for (qsizetype i = 0; i < albums.size(); ++i) {
                        const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                        arr.append(albumToJson(albums.at(i), rep));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("albums"), arr},
                        });
                    }
                    return;
                }
                QVector<AlbumRow> rows;
                const auto &albums = res.value->albums;
                const auto &repPaths = res.value->albumRepresentativePaths;
                rows.reserve(albums.size());
                for (qsizetype i = 0; i < albums.size(); ++i) {
                    const QString rep = i < repPaths.size() ? repPaths.at(i) : QString{};
                    rows.push_back({albums.at(i), rep});
                }
                finish(std::move(rows));
            });
        return {};
    }

    reader->read(ctx, 1,
        [artist, mode](LibraryReader::Stores &stores) -> QVector<AlbumRow> {
            QVector<AlbumRow> rows;
            if (artist.isEmpty()) {
                const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
                rows.reserve(all.size());
                for (const Database::AlbumWithPath &entry : all) {
                    rows.push_back({entry.album, entry.representativePath});
                }
                return rows;
            }
            if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                const QVector<Album> albums = stores.library.albumsForArtist(artist);
                QHash<QString, QString> firstPathByAlbum;
                for (const Track &t : stores.library.tracksForArtist(artist)) {
                    if (!firstPathByAlbum.contains(t.albumTitle)) {
                        firstPathByAlbum.insert(t.albumTitle, t.path);
                    }
                }
                rows.reserve(albums.size());
                for (const Album &a : albums) {
                    rows.push_back({a, firstPathByAlbum.value(a.title)});
                }
                return rows;
            }
            const QVector<Database::AlbumWithPath> all = stores.library.allAlbumsWithRepresentativePath();
            QHash<QString, Database::AlbumWithPath> albumByKey;
            albumByKey.reserve(all.size());
            for (const Database::AlbumWithPath &entry : all) {
                albumByKey.insert(entry.album.albumArtistName + QLatin1Char('\x1f') + entry.album.title, entry);
            }
            struct MatchedAlbum {
                int trackCount = 0;
                QString firstTrackPath;
            };
            QHash<QString, MatchedAlbum> matchedByKey;
            QStringList orderKeys;
            for (const Track &t : stores.library.allTracks()) {
                if (!legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                    continue;
                }
                const QString albumKey = t.albumArtistName + QLatin1Char('\x1f') + t.albumTitle;
                auto it = matchedByKey.find(albumKey);
                if (it == matchedByKey.end()) {
                    orderKeys.push_back(albumKey);
                    matchedByKey.insert(albumKey, {1, t.path});
                } else {
                    ++it->trackCount;
                }
            }
            rows.reserve(orderKeys.size());
            for (const QString &albumKey : orderKeys) {
                const MatchedAlbum m = matchedByKey.value(albumKey);
                const auto albIt = albumByKey.constFind(albumKey);
                if (albIt != albumByKey.cend()) {
                    Album alb = albIt->album;
                    alb.trackCount = m.trackCount;
                    const QString rep = !albIt->representativePath.isEmpty() ? albIt->representativePath : m.firstTrackPath;
                    rows.push_back({std::move(alb), rep});
                }
            }
            return rows;
        },
        [ctx, finish = std::move(finish), sharedReply](Async::Result<QVector<AlbumRow>> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTracks(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const BrowseGroupMode mode = browseGroupModeFromKey(args.value(QStringLiteral("group_mode")).toString());
    const QString artist = args.value(QStringLiteral("artist")).toString();
    QStringList albums;
    if (args.contains(QStringLiteral("albums")) && args.value(QStringLiteral("albums")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("albums")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) albums.append(v.toString());
        }
    }
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = parseSortDescending(args);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    MusicSort::SortField field = MusicSort::SortField::TrackNumber;
    if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
    else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
    else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
    else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
    else if (sortKey == QLatin1String("year")) field = MusicSort::SortField::Year;
    else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
    else if (sortKey == QLatin1String("date")) field = MusicSort::SortField::DateAdded;

    struct TrackPage {
        QVector<Track> tracks;
        QSet<QString> neverRadio;
        QSet<QString> noLearn;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finish = [this, sharedReply, filter, field, descending, offset, limit](TrackPage page) mutable {
        auto &tracks = page.tracks;
        if (!filter.isEmpty()) {
            QVector<Track> matched;
            matched.reserve(tracks.size());
            for (const Track &t : tracks) {
                if (t.title.contains(filter, Qt::CaseInsensitive)
                    || t.artistName.contains(filter, Qt::CaseInsensitive)
                    || t.albumTitle.contains(filter, Qt::CaseInsensitive)
                    || t.albumArtistName.contains(filter, Qt::CaseInsensitive)
                    || t.filename.contains(filter, Qt::CaseInsensitive)) {
                    matched.push_back(t);
                }
            }
            tracks = std::move(matched);
        }

        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);

        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &page.neverRadio;
        ctx.noLearnPaths = &page.noLearn;

        QJsonArray arr;
        for (int i = start; i < end; ++i) {
            arr.append(trackToJson(tracks.at(i), -1, &ctx));
        }
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), arr},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *reqCtx = new QObject(this);
    if (reader->readsLocalCatalogue()) {
        LibraryReader::CatalogueQuery query;
        query.page = LibraryReader::CatalogueQuery::Page::Tracks;
        query.artist = artist;
        query.albums = albums;
        query.groupMode = mode;
        query.showPlaceholders = false;
        query.allArtists = artist.isEmpty();
        query.applySlice = true;
        query.sliceOffset = offset;
        query.sliceLimit = limit > 0 ? std::optional<int>(limit) : std::nullopt;
        query.filter = filter;
        query.sortField = field;
        query.sortDescending = descending;
        reader->localCatalogue(reqCtx, 1, std::move(query),
            [this, reqCtx, finish = std::move(finish), sharedReply, offset, limit](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                reqCtx->deleteLater();
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                    return;
                }
                if (res.value->totalCount >= 0) {
                    const int total = res.value->totalCount;
                    const int start = std::min(offset, total);
                    const int end = start + static_cast<int>(res.value->tracks.size());
                    TrackJsonContext jsonCtx;
                    jsonCtx.radioPickPaths = &m_core.m_radioPickPaths;
                    QJsonArray arr;
                    for (const Track &t : res.value->tracks) {
                        arr.append(trackToJson(t, -1, &jsonCtx));
                    }
                    if (*sharedReply) {
                        (*sharedReply)({
                            {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
                            {QStringLiteral("total_count"), total},
                            {QStringLiteral("offset"), start},
                            {QStringLiteral("limit"), limit},
                            {QStringLiteral("has_more"), end < total},
                            {QStringLiteral("tracks"), arr},
                        });
                    }
                    return;
                }
                TrackPage page;
                page.tracks = std::move(res.value->tracks);
                finish(std::move(page));
            });
        return {};
    }

    reader->read(reqCtx, 1,
        [artist, albums, mode](LibraryReader::Stores &stores) -> TrackPage {
            TrackPage page;
            if (artist.isEmpty()) {
                page.tracks = stores.library.allTracks(albums);
            } else if (mode == BrowseGroupMode::AlbumArtist || mode == BrowseGroupMode::AlbumArtistCombined) {
                page.tracks = stores.library.tracksForArtist(artist, albums);
            } else {
                const QVector<Track> all = stores.library.allTracks(albums);
                page.tracks.reserve(all.size());
                for (const Track &t : all) {
                    if (legacyLabelsMatchGroup(legacyGroupLabelsForTrack(stores, t, mode), artist)) {
                        page.tracks.push_back(t);
                    }
                }
            }
            page.neverRadio = stores.library.flaggedPaths(Database::TrackFlag::NeverRadio);
            page.noLearn = stores.library.flaggedPaths(Database::TrackFlag::NoLearn);
            return page;
        },
        [reqCtx, finish = std::move(finish), sharedReply](Async::Result<TrackPage> res) mutable {
            reqCtx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Library read failed") : res.error.message));
                return;
            }
            finish(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryTrackDetails(const QJsonObject &args)
{
    const QString pathArg = args.value(QStringLiteral("path")).toString();
    const QString recordingArg = args.value(QStringLiteral("recording")).toString();
    const QString fileArg = args.value(QStringLiteral("file")).toString();
    if (pathArg.isEmpty() && recordingArg.isEmpty() && fileArg.isEmpty()) {
        return makeError(QStringLiteral("library-track-details requires \"path\", \"recording\", or \"file\""),
                         QStringLiteral("invalid-request"));
    }

    Track resolved;
    if (!recordingArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("recording"), recordingArg);
        if (!tracks.isEmpty()) resolved = tracks.front();
    } else if (!fileArg.isEmpty()) {
        const auto tracks = m_core.portableTracks(QStringLiteral("file"), fileArg);
        if (!tracks.isEmpty()) resolved = tracks.front();
    } else {
        const auto sources = m_core.radioSources();
        resolved = m_core.ipcPathTrack(sources, pathArg);
        if (resolved.path.isEmpty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(QDir::cleanPath(pathArg));
        }
    }
    if (resolved.path.isEmpty()) {
        return makeError(QStringLiteral("Track not found"), QStringLiteral("not-found"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct DetailBundle {
        Track track;
        MetadataBlob::FullMetadata fullMeta;
        QStringList genres;
        bool neverRadio = false;
        bool noLearn = false;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto sendBundle = [this, sharedReply](DetailBundle bundle) mutable {
        QSet<QString> neverSet;
        QSet<QString> noLearnSet;
        if (bundle.neverRadio) neverSet.insert(bundle.track.path);
        if (bundle.noLearn) noLearnSet.insert(bundle.track.path);
        TrackJsonContext ctx;
        ctx.radioPickPaths = &m_core.m_radioPickPaths;
        ctx.neverRadioPaths = &neverSet;
        ctx.noLearnPaths = &noLearnSet;

        QJsonObject tagsObj;
        for (auto it = bundle.fullMeta.tags.cbegin(); it != bundle.fullMeta.tags.cend(); ++it) {
            tagsObj.insert(it.key(), QJsonArray::fromStringList(it.value()));
        }
        const QString codec = !bundle.track.codec.isEmpty() ? bundle.track.codec : bundle.fullMeta.codec;
        const int sampleRate = bundle.track.sampleRateHz > 0 ? bundle.track.sampleRateHz : bundle.fullMeta.sampleRateHz;
        const int bitrate = bundle.track.bitrateKbps > 0 ? bundle.track.bitrateKbps : bundle.fullMeta.bitrateKbps;
        const int bitDepth = bundle.track.bitDepth > 0 ? bundle.track.bitDepth : bundle.fullMeta.bitDepth;
        const int channels = bundle.track.channels > 0 ? bundle.track.channels : bundle.fullMeta.channels;

        QJsonObject trackObj = trackToJson(bundle.track, -1, &ctx);
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("found"), true},
                {QStringLiteral("track"), trackObj},
                {QStringLiteral("audio"), QJsonObject{
                    {QStringLiteral("codec"), codec},
                    {QStringLiteral("sample_rate_hz"), sampleRate},
                    {QStringLiteral("bitrate_kbps"), bitrate},
                    {QStringLiteral("bit_depth"), bitDepth},
                    {QStringLiteral("channels"), channels},
                    {QStringLiteral("duration_ms"), bundle.track.durationMs},
                    {QStringLiteral("file_size"), bundle.track.fileSize},
                    {QStringLiteral("file_mtime"), bundle.track.fileMtime},
                }},
                {QStringLiteral("metadata"), QJsonObject{
                    {QStringLiteral("tags"), tagsObj},
                }},
                {QStringLiteral("genres"), QJsonArray::fromStringList(bundle.genres)},
                {QStringLiteral("rating"), QJsonObject{
                    {QStringLiteral("file_rating"), bundle.track.rating0To100},
                    {QStringLiteral("effective_rating"), bundle.track.effectiveRating0To100},
                    {QStringLiteral("has_user_rating"), bundle.track.hasUserRating},
                    {QStringLiteral("user_rating"),
                     (bundle.track.hasUserRating && bundle.track.effectiveRating0To100 >= 0)
                         ? bundle.track.effectiveRating0To100 : Rating::unset},
                }},
                {QStringLiteral("preference"), trackObj.value(QStringLiteral("preference"))},
                {QStringLiteral("flags"), QJsonObject{
                    {QStringLiteral("never_radio"), bundle.neverRadio},
                    {QStringLiteral("no_learn"), bundle.noLearn},
                }},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue() && resolved.localFile) {
        reader->localFileDetails(ctx, resolved,
            [this, ctx, resolved, sendBundle = std::move(sendBundle)](Async::Result<LibraryReader::LocalFileDetails> res) mutable {
                ctx->deleteLater();
                DetailBundle bundle;
                bundle.track = resolved;
                if (res.ok() && res.value && *res.value) {
                    bundle.track = (*res.value)->first;
                    bundle.fullMeta = (*res.value)->second;
                    bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
                }
                bundle.neverRadio = m_core.trackFlag(bundle.track.path, QStringLiteral("never_radio"));
                bundle.noLearn = m_core.trackFlag(bundle.track.path, QStringLiteral("no_learn"));
                sendBundle(std::move(bundle));
            });
        return {};
    }

    reader->read(ctx, 1,
        [resolved](LibraryReader::Stores &stores) -> DetailBundle {
            DetailBundle bundle;
            bundle.track = stores.library.trackForPath(resolved.path);
            if (bundle.track.path.isEmpty()) bundle.track = resolved;
            stores.library.enrichTrackForStatus(bundle.track);
            bundle.fullMeta = stores.library.fullMetadata(bundle.track.path);
            bundle.genres = stores.library.genresForTrack(bundle.track.path);
            if (bundle.genres.isEmpty()) {
                bundle.genres = bundle.fullMeta.tags.value(QStringLiteral("GENRE"));
            }
            bundle.neverRadio = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NeverRadio);
            bundle.noLearn = stores.library.trackFlag(bundle.track.path, Database::TrackFlag::NoLearn);
            return bundle;
        },
        [ctx, sendBundle = std::move(sendBundle), sharedReply](Async::Result<DetailBundle> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Track details failed") : res.error.message));
                return;
            }
            sendBundle(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleLibraryRootsList()
{
    QJsonArray roots;
    if (m_core.m_database != nullptr) {
        for (const ScanRoot &r : m_core.m_database->scanRoots()) {
            roots.append(QJsonObject{
                {QStringLiteral("id"), r.id},
                {QStringLiteral("name"), r.name},
                {QStringLiteral("path"), r.path},
                {QStringLiteral("scan_enabled"), r.scanEnabled},
                {QStringLiteral("library_enabled"), r.libraryEnabled},
                {QStringLiteral("last_scanned_at"), r.lastScannedAt},
                {QStringLiteral("last_error"), r.lastError},
            });
        }
    }
    return {{QStringLiteral("roots"), roots}};
}

QJsonObject RuntimeIpcV2::handleLibraryScanStart(const QJsonObject &args)
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    const QString root = args.value(QStringLiteral("root")).toString().trimmed();
    const int rootId = args.value(QStringLiteral("root_id")).toInt(0);
    const bool force = args.value(QStringLiteral("force")).toBool(false);
    if (!root.isEmpty()) {
        m_core.m_scanService->startScan(QDir::cleanPath(root), rootId);
    } else {
        m_core.m_scanService->scanEnabledSourceDirectories(force);
    }
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("running"), m_core.m_scanService->running()},
        {QStringLiteral("scanning"), m_core.m_scanService->scanning()},
    };
}

QJsonObject RuntimeIpcV2::handleLibraryScanStatus()
{
    const bool running = m_core.m_scanService != nullptr && m_core.m_scanService->running();
    const bool scanning = m_core.m_scanService != nullptr && m_core.m_scanService->scanning();
    const bool idle = m_core.m_scanService == nullptr || m_core.m_scanService->idle();
    QJsonObject out{
        {QStringLiteral("running"), running},
        {QStringLiteral("scanning"), scanning},
        {QStringLiteral("idle"), idle},
        {QStringLiteral("revision"), static_cast<qint64>(m_libraryRevision)},
    };
    if (m_lastScanProgress) {
        out.insert(QStringLiteral("progress"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanProgress->enumerated},
            {QStringLiteral("total"), m_lastScanProgress->total},
            {QStringLiteral("processed"), m_lastScanProgress->processed},
            {QStringLiteral("remaining"), m_lastScanProgress->remaining},
            {QStringLiteral("phase"), m_lastScanProgress->phase},
            {QStringLiteral("background"), m_lastScanProgress->background},
        });
    } else {
        out.insert(QStringLiteral("progress"), QJsonValue::Null);
    }
    if (m_lastScanOutcome) {
        out.insert(QStringLiteral("last_outcome"), QJsonObject{
            {QStringLiteral("enumerated"), m_lastScanOutcome->enumerated},
            {QStringLiteral("indexed"), m_lastScanOutcome->indexed},
            {QStringLiteral("skipped"), m_lastScanOutcome->skipped},
            {QStringLiteral("canceled"), m_lastScanOutcome->canceled},
            {QStringLiteral("background"), m_lastScanOutcome->background},
            {QStringLiteral("error"), m_lastScanOutcome->error},
        });
    } else {
        out.insert(QStringLiteral("last_outcome"), QJsonValue::Null);
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleLibraryScanCancel()
{
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->cancel();
    return {
        {QStringLiteral("canceled"), true},
        {QStringLiteral("running"), m_core.m_scanService->running()},
    };
}

// ============================================================================
// 2. 98k Search
// ============================================================================

QJsonObject RuntimeIpcV2::handleSearchQuery(const QJsonObject &args, bool legacyShape)
{
    const QString query = args.value(QStringLiteral("query")).toString().trimmed();
    if (query.isEmpty()) {
        return makeError(QStringLiteral("search needs a non-empty \"query\""), QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    PendingSearchRequest req;
    req.queryId = args.contains(QStringLiteral("query_id"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("query_id")).toInteger(0)))
        : m_nextSearchQueryId++;
    if (req.queryId == 0) req.queryId = m_nextSearchQueryId++;
    req.query = query;
    req.fuzzy = args.value(QStringLiteral("fuzzy")).toBool(false);
    req.offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    req.limit = legacyShape
        ? parseClampedInt(args, QStringLiteral("limit"), 50, 1, 500)
        : parseClampedInt(args, QStringLiteral("limit"), kDefaultSearchLimit, 0, kMaxCollectionLimit);
    req.includeSpans = !legacyShape && args.value(QStringLiteral("include_spans")).toBool(true);
    req.legacyShape = legacyShape;
    req.reply = std::move(reply);

    dispatchOrQueueSearch(std::move(req));
    return {};
}

void RuntimeIpcV2::dispatchOrQueueSearch(PendingSearchRequest req)
{
    (void)ensureSearchWorker();
    if (m_searchState == SearchIndexState::Cold || m_searchState == SearchIndexState::Loading) {
        m_pendingSearchQueries.push_back(std::move(req));
        return;
    }
    executeSearchRequest(std::move(req));
}

void RuntimeIpcV2::flushPendingSearchRequests()
{
    auto pending = std::exchange(m_pendingSearchQueries, {});
    for (auto &req : pending) {
        executeSearchRequest(std::move(req));
    }
}

void RuntimeIpcV2::executeSearchRequest(PendingSearchRequest req)
{
    if (m_shuttingDown || m_searchWorker == nullptr) {
        if (req.reply) req.reply(makeError(QStringLiteral("Search worker is unavailable")));
        return;
    }
    const auto submitStart = std::chrono::steady_clock::now();
    const quint64 queryId = req.queryId;
    const QString query = req.query;
    const bool fuzzy = req.fuzzy;
    m_searchWorker->submitDetailedQuery(
        queryId, query, fuzzy, this,
        [this, req = std::move(req), submitStart](Search::DetailedQueryResult res) mutable {
            if (!req.reply) return;
            const int totalResults = static_cast<int>(res.results.size());
            const auto [start, end] = computeCollectionSlice(totalResults, req.offset, req.limit);

            if (req.legacyShape) {
                QJsonArray resultsArr;
                for (int i = start; i < end; ++i) {
                    const Track track = Search::trackFromRecord(res.results.at(i).rec);
                    resultsArr.append(serializeTrack(track));
                }
                req.reply({{QStringLiteral("results"), resultsArr}});
                return;
            }

            const auto spansStart = std::chrono::steady_clock::now();
            const Search::SearchQuery parsed = req.includeSpans ? Search::SearchQuery::parse(req.query) : Search::SearchQuery{};
            QJsonArray resultsArr;
            for (int i = start; i < end; ++i) {
                const auto &scored = res.results.at(i);
                const Track track = Search::trackFromRecord(scored.rec);
                QJsonObject entry{
                    {QStringLiteral("score"), scored.score},
                    {QStringLiteral("track"), serializeTrack(track)},
                };
                if (req.includeSpans) {
                    entry.insert(QStringLiteral("spans"), computeResultSpans(track, parsed, req.fuzzy));
                }
                resultsArr.append(std::move(entry));
            }
            const auto spansEnd = std::chrono::steady_clock::now();
            const qint64 spansUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - spansStart).count();
            const qint64 totalUs = std::chrono::duration_cast<std::chrono::microseconds>(spansEnd - submitStart).count();

            req.reply({
                {QStringLiteral("query_id"), static_cast<qint64>(req.queryId)},
                {QStringLiteral("index_state"), searchIndexStateName()},
                {QStringLiteral("indexed_tracks"), res.indexedTracks},
                {QStringLiteral("total_matches"), res.totalMatches},
                {QStringLiteral("hidden_matches"), res.hiddenMatches},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), req.limit},
                {QStringLiteral("has_more"), end < totalResults},
                {QStringLiteral("timing_us"), QJsonObject{
                    {QStringLiteral("parse_us"), res.parseUs},
                    {QStringLiteral("match_us"), res.matchUs},
                    {QStringLiteral("spans_us"), spansUs},
                    {QStringLiteral("total_us"), totalUs},
                    {QStringLiteral("narrowing_cache_hit"), res.narrowingCacheHit},
                }},
                {QStringLiteral("results"), resultsArr},
            });
        });
}

QJsonObject RuntimeIpcV2::handleSearchStatus()
{
    (void)ensureSearchWorker();
    return {
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
        {QStringLiteral("last_error"), m_searchLastError},
    };
}

QJsonObject RuntimeIpcV2::handleSearchRebuild()
{
    auto *worker = ensureSearchWorker();
    m_searchState = m_indexedTracks > 0 ? SearchIndexState::Refreshing : SearchIndexState::Loading;
    QMetaObject::invokeMethod(worker, &Search::SearchWorker::rebuildIndex, Qt::QueuedConnection);
    return {
        {QStringLiteral("rebuilding"), true},
        {QStringLiteral("index_state"), searchIndexStateName()},
        {QStringLiteral("indexed_tracks"), m_indexedTracks},
    };
}

// ============================================================================
// 3. Artwork
// ============================================================================

QString RuntimeIpcV2::artworkFilesDir() const
{
    const QString cacheDir = AppPaths::cacheDir(m_core.m_stores.profile(), true);
    const QString dirPath = cacheDir + QStringLiteral("/artwork-files");
    QDir dir(dirPath);
    if (!dir.exists()) {
        dir.mkpath(QStringLiteral("."));
    }
#ifdef Q_OS_UNIX
    ::chmod(QFile::encodeName(dirPath).constData(), 0700);
#endif
    return dirPath;
}

QString RuntimeIpcV2::materializeArtworkPng(const QString &cacheKey, const QByteArray &png,
                                            bool forceReplace, bool *newlyMaterialized) const
{
    if (newlyMaterialized != nullptr) *newlyMaterialized = false;
    if (cacheKey.isEmpty() || png.isEmpty()) return {};
    const QString dirPath = artworkFilesDir();
    const QString filePath = dirPath + QLatin1Char('/') + sanitizeArtworkFilename(cacheKey) + QStringLiteral(".png");
    const QFileInfo existing(filePath);
    if (!forceReplace && existing.isFile() && existing.size() > 0) {
        return filePath;
    }
    const auto outcome = FilePublish::publish(filePath, png, forceReplace);
    if (outcome == FilePublish::Outcome::Published) {
        if (newlyMaterialized != nullptr) *newlyMaterialized = true;
        return filePath;
    }
    if (outcome == FilePublish::Outcome::Exists) {
        return filePath;
    }
    return {};
}

void RuntimeIpcV2::rememberLocalArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_localArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_localArtworkMisses.clear();
    }
    m_localArtworkMisses.insert(key);
}

void RuntimeIpcV2::rememberExtensionArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_extensionArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_extensionArtworkMisses.clear();
    }
    m_extensionArtworkMisses.insert(key);
}

void RuntimeIpcV2::publishArtworkUpdatedEvent(const QString &cacheKey, const QString &path, bool invalidated)
{
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("artwork_updated")}, {
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("path"), path},
        {QStringLiteral("invalidated"), invalidated},
    });
}

QJsonObject RuntimeIpcV2::buildArtworkReply(bool hit, const QString &cacheKey, int width, int height,
                                            const QByteArray &png, const QString &delivery,
                                            bool isCurrentTrack, const QString &currentTrackIdentity,
                                            const QString &missStatus, bool forceReplace,
                                            bool *newlyMaterializedOut, QString *materializedPathOut)
{
    if (newlyMaterializedOut != nullptr) *newlyMaterializedOut = false;
    if (materializedPathOut != nullptr) materializedPathOut->clear();

    if (!hit || png.isEmpty()) {
        return {
            {QStringLiteral("hit"), false},
            {QStringLiteral("status"), missStatus},
            {QStringLiteral("key"), QString{}},
            {QStringLiteral("cache_key"), QString{}},
            {QStringLiteral("width"), 0},
            {QStringLiteral("height"), 0},
            {QStringLiteral("mime"), QStringLiteral("image/png")},
        };
    }

    QString path;
    bool newlyMaterialized = false;
    if (delivery != QLatin1String("base64")) {
        path = materializeArtworkPng(cacheKey, png, forceReplace, &newlyMaterialized);
    }
    if (newlyMaterializedOut != nullptr) *newlyMaterializedOut = newlyMaterialized;
    if (materializedPathOut != nullptr) *materializedPathOut = path;

    if (isCurrentTrack) {
        m_currentArtworkTrackIdentity = currentTrackIdentity;
        m_currentArtworkKey = cacheKey;
        if (!path.isEmpty()) m_currentArtworkPath = path;
    }

    QJsonObject out{
        {QStringLiteral("hit"), true},
        {QStringLiteral("status"), QStringLiteral("ready")},
        {QStringLiteral("key"), cacheKey},
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("width"), width},
        {QStringLiteral("height"), height},
        {QStringLiteral("mime"), QStringLiteral("image/png")},
    };
    if (delivery == QLatin1String("base64")) {
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(png.toBase64()));
    } else if (!path.isEmpty()) {
        out.insert(QStringLiteral("path"), path);
    } else if (delivery == QLatin1String("auto")) {
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(png.toBase64()));
    } else {
        return makeError(QStringLiteral("Failed to materialize artwork file"));
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleArtworkResolve(const QJsonObject &args)
{
    QString source = args.value(QStringLiteral("source")).toString().trimmed().toLower();
    QString directory = args.value(QStringLiteral("directory")).toString();
    QString path = args.value(QStringLiteral("path")).toString();
    QString extensionId = args.value(QStringLiteral("extension_id")).toString();
    QString connectionId = args.value(QStringLiteral("connection_id")).toString();
    QString artworkRef = args.value(QStringLiteral("artwork_ref")).toString();
    QString sha256 = args.value(QStringLiteral("sha256")).toString();
    const bool forceCheck = args.value(QStringLiteral("force_check")).toBool(false);
    const int requestedSize = parseClampedInt(args, QStringLiteral("size"), 256, 16, ArtworkSizing::kMaxCoverSize);
    const int clampedLocalSize = std::clamp(requestedSize, ArtworkSizing::kMinCoverSize, ArtworkSizing::kMaxCoverSize);
    const int snappedSize = ArtworkSizing::ladderSize(static_cast<double>(clampedLocalSize), 1.0);
    const ExtensionArtwork::Size extSize = extensionArtworkSizeForPixels(requestedSize);
    QString delivery = args.value(QStringLiteral("delivery")).toString().trimmed().toLower();
    if (delivery.isEmpty()) delivery = QStringLiteral("path");
    if (delivery != QLatin1String("path") && delivery != QLatin1String("base64") && delivery != QLatin1String("auto")) {
        return makeError(QStringLiteral("artwork-resolve \"delivery\" must be path, base64, or auto"),
                         QStringLiteral("invalid-request"));
    }

    bool isCurrentTrack = false;
    QString currentIdentity;
    if (source == QLatin1String("current")) {
        isCurrentTrack = true;
        const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
        if (cur.path.isEmpty()) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("definitive_missing"));
        }
        currentIdentity = artworkKeyForTrack(cur);
        if (cur.hasServiceSource()) {
            source = QStringLiteral("extension");
            if (const auto media = MediaRef::fromUri(cur.path)) extensionId = media->extensionId;
            else if (cur.extensionListing) extensionId = cur.extensionListing->ownerExtension;
            connectionId = cur.extensionConnectionId;
            artworkRef = cur.extensionArtworkRef;
            sha256 = cur.extensionArtworkSha256;
        } else {
            source = QStringLiteral("local");
            path = cur.path;
            directory = !cur.parentDir.isEmpty() ? cur.parentDir : QFileInfo(cur.path).absolutePath();
        }
    } else if (source.isEmpty()) {
        source = (!extensionId.isEmpty() || !artworkRef.isEmpty())
            ? QStringLiteral("extension")
            : QStringLiteral("local");
    }

    if (source == QLatin1String("local")) {
        if (directory.isEmpty() && !path.isEmpty()) {
            directory = QFileInfo(path).absolutePath();
        }
        if (directory.isEmpty() && path.isEmpty()) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("definitive_missing"));
        }
        const QString negKey = localArtworkNegativeKey(directory, path, snappedSize);
        if (forceCheck) {
            m_localArtworkMisses.remove(negKey);
        } else if (m_localArtworkMisses.contains(negKey)) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("definitive_missing"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const QString token = QStringLiteral("ipc-art-%1").arg(m_nextArtworkToken++);
        m_pendingArtwork.insert(token, {directory, path, negKey, delivery, forceCheck,
                                        isCurrentTrack, currentIdentity, std::move(reply)});
        ensureArtworkCache()->requestArtworkPng(token, directory, path, snappedSize, m_artworkGeneration);
        return {};
    }

    if (source == QLatin1String("extension")) {
        if (extensionId.isEmpty() || artworkRef.isEmpty()) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("definitive_missing"));
        }
        if (m_core.m_extensions == nullptr) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("transient_missing"));
        }
        const QString negKey = extensionArtworkNegativeKey(extensionId, connectionId, artworkRef, sha256, extSize);
        if (forceCheck) {
            m_extensionArtworkMisses.remove(negKey);
        } else if (m_extensionArtworkMisses.contains(negKey)) {
            return buildArtworkReply(false, {}, 0, 0, {}, delivery, false, {}, QStringLiteral("definitive_missing"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        PendingExtensionArtworkRequest req{
            extensionId, connectionId, artworkRef, sha256, extSize, negKey,
            delivery, forceCheck, isCurrentTrack, currentIdentity, std::move(reply),
        };
        if (!forceCheck) {
            if (const auto key = m_core.m_extensions->trackThumbnailCacheKey(
                    extensionId, connectionId, artworkRef, sha256, extSize)) {
                const quint64 token = m_nextArtworkToken++;
                m_pendingExtensionArtwork.insert(token, std::move(req));
                ensureArtworkCache()->lookupExtensionRenditionPng(m_artworkRouteId, token, *key);
                return {};
            }
        }
        resolveExtensionArtworkViaHelper(std::move(req));
        return {};
    }

    return makeError(QStringLiteral("artwork-resolve \"source\" must be local, extension, or current"),
                     QStringLiteral("invalid-request"));
}

void RuntimeIpcV2::onArtworkPngReady(const QString &token, const QString &cacheKey, int width, int height,
                                     const QByteArray &png, quint64 generation)
{
    Q_UNUSED(generation);
    auto it = m_pendingArtwork.find(token);
    if (it == m_pendingArtwork.end()) return;
    auto req = std::move(it.value());
    m_pendingArtwork.erase(it);
    m_localArtworkMisses.remove(req.negativeCacheKey);

    bool newlyMaterialized = false;
    QString materializedPath;
    const QJsonObject payload = buildArtworkReply(
        true, cacheKey, width, height, png, req.delivery,
        req.isCurrentTrack, req.currentTrackIdentity,
        QStringLiteral("definitive_missing"), req.forceCheck,
        &newlyMaterialized, &materializedPath);
    if (req.reply) {
        req.reply(payload);
    }
    if (!payload.contains(QStringLiteral("error")) && (newlyMaterialized || req.forceCheck)) {
        publishArtworkUpdatedEvent(cacheKey, materializedPath, /*invalidated=*/false);
    }
}

void RuntimeIpcV2::onArtworkPngMissing(const QString &token, quint64 generation)
{
    Q_UNUSED(generation);
    auto it = m_pendingArtwork.find(token);
    if (it == m_pendingArtwork.end()) return;
    auto req = std::move(it.value());
    m_pendingArtwork.erase(it);

    const QFileInfo fileInfo(req.filePath);
    const QFileInfo dirInfo(req.directory);
    const bool fileCheckOk = req.filePath.isEmpty() || (fileInfo.isFile() && fileInfo.isReadable());
    const bool dirCheckOk = req.directory.isEmpty() || (dirInfo.isDir() && dirInfo.isReadable());
    const bool anyPresent = (!req.filePath.isEmpty() && fileInfo.isFile())
        || (!req.directory.isEmpty() && dirInfo.isDir());
    const bool definitiveMiss = anyPresent && fileCheckOk && dirCheckOk;
    if (definitiveMiss) {
        rememberLocalArtworkMiss(req.negativeCacheKey);
    }
    const QString status = definitiveMiss
        ? QStringLiteral("definitive_missing")
        : QStringLiteral("transient_missing");
    if (req.reply) {
        req.reply(buildArtworkReply(false, {}, 0, 0, {}, req.delivery, false, {}, status));
    }
}

void RuntimeIpcV2::onExtensionRenditionPngReady(QUuid route, quint64 token, const QString &cacheKey,
                                                int width, int height, const QByteArray &png)
{
    if (route != m_artworkRouteId) return;
    auto it = m_pendingExtensionArtwork.find(token);
    if (it == m_pendingExtensionArtwork.end()) return;
    auto req = std::move(it.value());
    m_pendingExtensionArtwork.erase(it);
    if (!png.isEmpty()) {
        m_extensionArtworkMisses.remove(req.negativeCacheKey);
        bool newlyMaterialized = false;
        QString materializedPath;
        const QJsonObject payload = buildArtworkReply(
            true, cacheKey, width, height, png, req.delivery,
            req.isCurrentTrack, req.currentTrackIdentity,
            QStringLiteral("definitive_missing"), req.forceCheck,
            &newlyMaterialized, &materializedPath);
        if (req.reply) {
            req.reply(payload);
        }
        if (!payload.contains(QStringLiteral("error")) && newlyMaterialized) {
            publishArtworkUpdatedEvent(cacheKey, materializedPath, /*invalidated=*/false);
        }
        return;
    }
    resolveExtensionArtworkViaHelper(std::move(req));
}

void RuntimeIpcV2::resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req)
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) {
        if (req.reply) {
            req.reply(buildArtworkReply(false, {}, 0, 0, {}, req.delivery, false, {},
                                        QStringLiteral("transient_missing")));
        }
        return;
    }
    const QPointer<RuntimeIpcV2> guard(this);
    const QString extId = req.extensionId;
    const QString connId = req.connectionId;
    const QString artRef = req.artworkRef;
    const QString sha256 = req.sha256;
    const ExtensionArtwork::Size size = req.size;
    m_core.m_extensions->requestTrackThumbnailDetailed(
        extId, connId, artRef,
        [guard, req = std::move(req)](QByteArray rgba, int side,
                                      std::optional<ExtensionArtwork::CacheKey> admissionKey,
                                      QString errorCode) mutable {
            if (!guard || guard->m_shuttingDown || !req.reply) return;
            if (rgba.isEmpty() || side <= 0) {
                const bool definitive = (errorCode == QLatin1String("not_found")
                                         || errorCode == QLatin1String("not-found")
                                         || errorCode == QLatin1String("no_artwork")
                                         || errorCode == QLatin1String("invalid_ref"));
                if (definitive) {
                    guard->rememberExtensionArtworkMiss(req.negativeCacheKey);
                }
                req.reply(guard->buildArtworkReply(
                    false, {}, 0, 0, {}, req.delivery, false, {},
                    definitive ? QStringLiteral("definitive_missing") : QStringLiteral("transient_missing")));
                return;
            }
            const QByteArray png = ArtworkCodec::encodePng(
                ArtworkImage{side, side, ArtworkImage::Format::Rgba8888, rgba});
            if (png.isEmpty()) {
                req.reply(guard->buildArtworkReply(false, {}, 0, 0, {}, req.delivery, false, {},
                                                   QStringLiteral("transient_missing")));
                return;
            }
            guard->m_extensionArtworkMisses.remove(req.negativeCacheKey);
            if (admissionKey) {
                guard->ensureArtworkCache()->storeExtensionRenditionRgba(*admissionKey, side, rgba);
            }
            const QString key = admissionKey
                ? (QStringLiteral("extension_1_") + admissionKey->digest)
                : (QStringLiteral("ext_") + hashHexShort(
                       req.extensionId + QLatin1Char('|') + req.connectionId + QLatin1Char('|')
                       + req.artworkRef + QLatin1Char('|') + req.sha256 + QLatin1Char('|')
                       + QString::number(side)));
            bool newlyMaterialized = false;
            QString materializedPath;
            const QJsonObject payload = guard->buildArtworkReply(
                true, key, side, side, png, req.delivery,
                req.isCurrentTrack, req.currentTrackIdentity,
                QStringLiteral("definitive_missing"), req.forceCheck,
                &newlyMaterialized, &materializedPath);
            req.reply(payload);
            if (!payload.contains(QStringLiteral("error"))) {
                guard->publishArtworkUpdatedEvent(key, materializedPath, /*invalidated=*/false);
            }
        },
        sha256, size);
}

void RuntimeIpcV2::onArtworkUsageChanged(const ArtworkCacheUsage &usage)
{
    m_lastArtworkUsage = usage;
    const QJsonObject payload{
        {QStringLiteral("persistent"), usage.persistent},
        {QStringLiteral("covers"), usage.covers},
        {QStringLiteral("payload_bytes"), usage.payloadBytes},
        {QStringLiteral("disk_bytes"), usage.diskBytes},
        {QStringLiteral("budget_bytes"), usage.budgetBytes},
        {QStringLiteral("user_budget_bytes"), usage.inputs.userBudgetBytes},
        {QStringLiteral("recommended_budget_bytes"), usage.recommendation.bytes},
        {QStringLiteral("limited_by_free_space"), usage.recommendation.limitedByFreeSpace},
    };
    auto waiters = std::exchange(m_pendingArtworkUsageReplies, {});
    for (auto &w : waiters) {
        if (w) w(payload);
    }
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_usage")}, payload);
}

QJsonObject RuntimeIpcV2::handleArtworkCacheStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_pendingArtworkUsageReplies.push_back(std::move(reply));
    ensureArtworkCache()->requestUsage();
    return {};
}

QJsonObject RuntimeIpcV2::handleArtworkCacheSetBudget(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("budget_bytes"))) {
        return makeError(QStringLiteral("artwork-cache-set-budget needs \"budget_bytes\""),
                         QStringLiteral("invalid-request"));
    }
    const qint64 budget = std::max<qint64>(0, args.value(QStringLiteral("budget_bytes")).toInteger(-1));
    if (m_core.m_state != nullptr) {
        m_core.m_state->setSetting(QStringLiteral("artwork.cacheBudgetBytes"), QString::number(budget));
    }
    ArtworkBudgetInputs inputs = m_lastArtworkUsage ? m_lastArtworkUsage->inputs : ArtworkBudgetInputs{};
    inputs.userBudgetBytes = budget;
    ensureArtworkCache()->setBudgetInputs(inputs);
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_budget")}, {
        {QStringLiteral("budget_bytes"), budget},
    });
    return {
        {QStringLiteral("budget_bytes"), budget},
        {QStringLiteral("automatic"), budget == 0},
    };
}

QJsonObject RuntimeIpcV2::handleArtworkCacheClear()
{
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    m_currentArtworkPath.clear();
    ++m_artworkGeneration;

    const QString dirPath = artworkFilesDir();
    QDir dir(dirPath);
    const QFileInfoList pngs = dir.entryInfoList(
        {QStringLiteral("*.png")}, QDir::Files | QDir::NoDotAndDotDot);
    int removedFiles = 0;
    for (const QFileInfo &info : pngs) {
        if (QFile::remove(info.absoluteFilePath())) {
            ++removedFiles;
        }
    }
    ensureArtworkCache()->clearCache();
    publishArtworkUpdatedEvent({}, {}, /*invalidated=*/true);
    return {
        {QStringLiteral("cleared"), true},
        {QStringLiteral("removed_files"), removedFiles},
    };
}

// ============================================================================
// 4. Queue & Transport Extras
// ============================================================================

bool RuntimeIpcV2::parseTracksOrPathsArg(const QJsonObject &args, QVector<Track> &out, QString &errOut) const
{
    if (args.contains(QStringLiteral("tracks")) && args.value(QStringLiteral("tracks")).isArray()) {
        for (const auto &item : args.value(QStringLiteral("tracks")).toArray()) {
            if (!item.isObject()) {
                errOut = QStringLiteral("Each track entry must be an object");
                return false;
            }
            const QJsonObject tObj = item.toObject();
            Track t;
            t.path = tObj.value(QStringLiteral("path")).toString();
            if (t.path.isEmpty()) {
                errOut = QStringLiteral("Track entry requires a non-empty \"path\"");
                return false;
            }
            t.title = tObj.value(QStringLiteral("title")).toString();
            if (t.title.isEmpty()) t.title = QFileInfo(t.path).completeBaseName();
            t.artistName = tObj.value(QStringLiteral("artist")).toString();
            t.albumTitle = tObj.value(QStringLiteral("album")).toString();
            t.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(0));
            t.queueOccurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
            t.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();
            out.push_back(std::move(t));
        }
        return true;
    }
    if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        const auto sources = m_core.radioSources();
        for (const auto &item : args.value(QStringLiteral("paths")).toArray()) {
            const QString p = item.toString();
            if (p.isEmpty()) continue;
            Track t = m_core.ipcPathTrack(sources, p);
            if (t.path.isEmpty() && QFileInfo::exists(p)) {
                t.path = QFileInfo(p).absoluteFilePath();
                t.title = QFileInfo(t.path).completeBaseName();
            }
            if (!t.path.isEmpty()) out.push_back(std::move(t));
        }
        return true;
    }
    errOut = QStringLiteral("Expected \"tracks\" or \"paths\" array");
    return false;
}

QJsonObject RuntimeIpcV2::handleQueuePlayNext(const QJsonObject &args, const QString &effectiveActor)
{
    QVector<Track> tracks;
    QString err;
    if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
    if (tracks.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));
    m_core.hydrateExtensionTracks(tracks);
    const int insertPos = std::clamp(
        m_core.m_player->playNextInsertIndex() >= 0
            ? m_core.m_player->playNextInsertIndex()
            : (m_core.m_player->queueIndex() >= 0 ? m_core.m_player->queueIndex() + 1
                                                  : static_cast<int>(m_core.m_player->queue().size())),
        0, static_cast<int>(m_core.m_player->queue().size()));
    m_core.m_player->playTracksNext(tracks, effectiveActor);
    m_core.scheduleExtensionQueueBackfill();
    QJsonArray addedIds;
    const auto &q = m_core.m_player->queue();
    for (int i = insertPos; i < std::min<int>(insertPos + static_cast<int>(tracks.size()), static_cast<int>(q.size())); ++i) {
        addedIds.append(q.at(i).queueOccurrenceId);
    }
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("added"), static_cast<int>(tracks.size())},
        {QStringLiteral("occurrence_ids"), addedIds},
        {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
        {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

QJsonObject RuntimeIpcV2::handleQueueDeduplicate(const QString &effectiveActor)
{
    const int removed = m_core.m_player->deduplicateQueue(effectiveActor);
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("removed"), removed},
        {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

QJsonObject RuntimeIpcV2::handleQueueCollapsePlayNext()
{
    m_core.m_player->collapsePlayNext();
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetAutoplay(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-autoplay needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setQueueAutoplay(args.value(QStringLiteral("enabled")).toBool());
    return {
        {QStringLiteral("enabled"), m_core.queueAutoplay()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetLiveMirror(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-live-mirror needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enabled = args.value(QStringLiteral("enabled")).toBool();
    m_core.m_queueSession->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    return {
        {QStringLiteral("enabled"), m_core.m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueLoadMore()
{
    if (m_core.dynamicQueueHasMore() && !m_core.dynamicQueueLoading()) {
        m_core.requestMoreDynamicQueueTracks();
    }
    return {
        {QStringLiteral("has_more"), m_core.dynamicQueueHasMore()},
        {QStringLiteral("loading"), m_core.dynamicQueueLoading()},
        {QStringLiteral("generated"), m_core.dynamicQueueIsGenerated()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistDiff(const QJsonObject &args)
{
    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool includeEphemeral = args.value(QStringLiteral("include_ephemeral")).toBool(false);

    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
    const bool isLinkedTarget = hasLinked
        && ((!coreId.isEmpty() && coreId == m_core.m_queueSession->sourcePlaylistCoreId())
            || (playlistId > 0 && playlistId == m_core.m_queueSession->sourcePlaylistId()));
    const QSet<QString> ephemeralIds = isLinkedTarget
        ? m_core.m_queueSession->ephemeralOccurrenceIds()
        : QSet<QString>{};
    const int playNextBegin = (isLinkedTarget && m_core.m_player != nullptr && m_core.m_player->queueIndex() >= 0)
        ? m_core.m_player->queueIndex() + 1
        : -1;
    const int playNextEnd = (isLinkedTarget && m_core.m_player != nullptr)
        ? m_core.m_player->playNextInsertIndex()
        : -1;

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [ctx, playlistId, coreId, liveQueue, ephemeralIds, playNextBegin, playNextEnd, includeEphemeral,
             reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> baseTracks;
                const auto items = res.value->items.value(found->id);
                baseTracks.reserve(items.size());
                for (const PlaylistItem &it : items) {
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                    }
                    if (track.queueOccurrenceId.isEmpty() && !it.occurrenceId.isEmpty()) {
                        track.queueOccurrenceId = it.occurrenceId;
                    }
                    baseTracks.push_back(std::move(track));
                }
                reply(buildQueuePlaylistDiffReply(
                    found->id, found->coreId, found->name, baseTracks, liveQueue,
                    ephemeralIds, playNextBegin, playNextEnd, includeEphemeral));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database != nullptr ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> baseTracks;
    baseTracks.reserve(items.size());
    for (qsizetype i = 0; i < items.size(); ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
        }
        baseTracks.push_back(std::move(track));
    }
    return buildQueuePlaylistDiffReply(
        pl.id, {}, pl.name, baseTracks, liveQueue,
        ephemeralIds, playNextBegin, playNextEnd, includeEphemeral);
}

QJsonObject RuntimeIpcV2::handleQueuePlaylistSync(const QJsonObject &args, const QString &effectiveActor)
{
    const QString direction = args.value(QStringLiteral("direction")).toString().trimmed().toLower();
    if (direction != QLatin1String("queue_to_playlist") && direction != QLatin1String("playlist_to_queue")) {
        return makeError(
            QStringLiteral("queue-playlist-sync \"direction\" must be queue_to_playlist or playlist_to_queue"),
            QStringLiteral("invalid-request"));
    }

    qint64 playlistId = args.value(QStringLiteral("playlist_id")).toInteger(0);
    QString coreId = args.value(QStringLiteral("core_id")).toString().trimmed();
    const bool hasLinked = m_core.m_queueSession != nullptr
        && m_core.m_queueSession->sourceKind() == QLatin1String("playlist");
    if (playlistId <= 0 && coreId.isEmpty() && hasLinked) {
        playlistId = m_core.m_queueSession->sourcePlaylistId();
        coreId = m_core.m_queueSession->sourcePlaylistCoreId();
    }
    if (playlistId <= 0 && coreId.isEmpty()) {
        return {
            {QStringLiteral("error"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("code"), QStringLiteral("no-linked-playlist")},
            {QStringLiteral("message"),
             QStringLiteral("Queue is not linked to a playlist and no playlist_id was provided")},
        };
    }

    auto applyPlaylistToQueue = [this, effectiveActor](const Playlist &pl, QVector<Track> tracks,
                                                       bool deferred) -> QJsonObject {
        if (m_core.m_queueSession == nullptr || m_core.m_player == nullptr) {
            return makeError(QStringLiteral("Queue session is unavailable"));
        }
        m_core.hydrateExtensionTracks(tracks);
        const Track activeTrack = m_core.m_player->currentTrack();
        if (!activeTrack.queueOccurrenceId.isEmpty() && !activeTrack.path.isEmpty()) {
            const QString activeKey = queuePlaylistCanonicalKey(activeTrack);
            for (Track &t : tracks) {
                if (queuePlaylistCanonicalKey(t) == activeKey) {
                    t.queueOccurrenceId = activeTrack.queueOccurrenceId;
                    break;
                }
            }
        }
        const bool alreadyLinked = m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
            && ((pl.id > 0 && m_core.m_queueSession->sourcePlaylistId() == pl.id)
                || (!pl.coreId.isEmpty() && m_core.m_queueSession->sourcePlaylistCoreId() == pl.coreId));
        if (!alreadyLinked) {
            m_core.m_queueSession->setQueueIdentity(
                QUuid::createUuid().toString(QUuid::WithoutBraces),
                QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
        }
        m_core.m_queueSession->setBasePlaylistTracks(tracks);
        const quint64 revBefore = m_core.m_player->queueRevision();
        m_core.m_queueSession->resetQueueToBasePlaylistFenced({}, effectiveActor);
        if (!tracks.isEmpty()) {
            m_core.m_queueSession->setBasePlaylistTracks(m_core.m_player->queue());
        }
        if (deferred && !m_core.m_inIpcCommand && m_core.m_player->queueRevision() == revBefore) {
            ++m_core.m_ipcEffectWatermark;
            m_core.publishIpcCoveringDelta(
                QStringLiteral("queue"),
                {QStringLiteral("queue-playlist-sync"), QStringLiteral("queue")},
                effectiveActor);
        }
        QJsonObject out{
            {QStringLiteral("playlist_id"), pl.id},
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
            {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
            {QStringLiteral("status"), m_core.ipcStatus()},
        };
        if (!pl.coreId.isEmpty()) out.insert(QStringLiteral("core_id"), pl.coreId);
        return out;
    };

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [this, ctx, playlistId, coreId, direction, applyPlaylistToQueue = std::move(applyPlaylistToQueue),
             sharedReply](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!*sharedReply) return;
                if (!res.ok() || !res.value) {
                    (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (playlistId > 0 && pl.id == playlistId)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    (*sharedReply)(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const Playlist targetPlaylist = *found;
                const QVector<PlaylistItem> existingItems = res.value->items.value(found->id);

                if (direction == QLatin1String("playlist_to_queue")) {
                    QVector<Track> tracks;
                    tracks.reserve(existingItems.size());
                    for (const PlaylistItem &it : existingItems) {
                        Track track = res.value->tracks.value(it.occurrenceId);
                        if (track.path.isEmpty()) {
                            track.path = it.trackPath;
                            track.title = it.titleSnapshot;
                            track.artistName = it.artistSnapshot;
                            track.albumTitle = it.albumSnapshot;
                            track.durationMs = it.durationMs;
                        }
                        if (!track.path.isEmpty()) {
                            tracks.push_back(std::move(track));
                        }
                    }
                    (*sharedReply)(applyPlaylistToQueue(targetPlaylist, std::move(tracks), /*deferred=*/true));
                    return;
                }

                // queue_to_playlist on Core store.
                QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
                auto runCoreSync = [this, targetPlaylist, existingItems, sharedReply](QVector<Track> tracks) mutable {
                    using namespace muzaiten::domain;
                    const std::string playlistCore = targetPlaylist.coreId.toStdString();

                    QHash<QString, std::string> existingByOcc;
                    QHash<QString, QVector<std::string>> existingByRec;
                    QHash<QString, QVector<std::string>> existingByBound;
                    QHash<QString, QVector<std::string>> existingByPath;
                    std::vector<std::string> allExistingOrder;
                    allExistingOrder.reserve(static_cast<std::size_t>(existingItems.size()));
                    for (const PlaylistItem &it : existingItems) {
                        if (it.occurrenceId.isEmpty()) continue;
                        const std::string occ = it.occurrenceId.toStdString();
                        allExistingOrder.push_back(occ);
                        existingByOcc.insert(it.occurrenceId, occ);
                        if (!it.recordingId.isEmpty()) existingByRec[it.recordingId].push_back(occ);
                        if (!it.boundSourceId.isEmpty()) existingByBound[it.boundSourceId].push_back(occ);
                        if (!it.trackPath.isEmpty()) existingByPath[it.trackPath].push_back(occ);
                    }

                    struct SyncState {
                        Playlist targetPlaylist;
                        QVector<Track> liveTracks;
                        std::vector<std::string> toRemove;
                        std::vector<PlaylistOccurrenceInput> newInputs;
                        QVector<int> newTrackIndices;
                        QVector<std::string> resolvedOrder;
                        std::vector<std::string> initialOrder;
                        std::shared_ptr<IpcServer::Reply> reply;
                    };
                    auto state = std::make_shared<SyncState>();
                    state->targetPlaylist = targetPlaylist;
                    state->liveTracks = tracks;
                    state->initialOrder = std::move(allExistingOrder);
                    state->resolvedOrder.reserve(tracks.size());
                    state->reply = sharedReply;

                    QSet<QString> usedOccs;
                    const auto takeUnused = [&](const QHash<QString, QVector<std::string>> &table, const QString &key) -> std::string {
                        if (key.isEmpty()) return {};
                        const auto it = table.constFind(key);
                        if (it == table.cend()) return {};
                        for (const std::string &cand : it.value()) {
                            const QString qCand = QString::fromStdString(cand);
                            if (!usedOccs.contains(qCand)) return cand;
                        }
                        return {};
                    };

                    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
                        const Track &t = tracks.at(i);
                        std::string matched;
                        if (!t.queueOccurrenceId.isEmpty() && existingByOcc.contains(t.queueOccurrenceId)
                            && !usedOccs.contains(t.queueOccurrenceId)) {
                            matched = existingByOcc.value(t.queueOccurrenceId);
                        }
                        if (matched.empty() && t.localCatalogue && !t.localCatalogue->recording.isEmpty()) {
                            matched = takeUnused(existingByRec, t.localCatalogue->recording);
                        }
                        if (matched.empty()) {
                            const QString boundKey = t.localFile ? t.localFile->id : t.extensionListingId;
                            matched = takeUnused(existingByBound, boundKey);
                        }
                        if (matched.empty() && !t.path.isEmpty()) {
                            matched = takeUnused(existingByPath, t.path);
                        }
                        if (!matched.empty()) {
                            usedOccs.insert(QString::fromStdString(matched));
                            state->resolvedOrder.push_back(std::move(matched));
                        } else {
                            state->newTrackIndices.push_back(static_cast<int>(state->resolvedOrder.size()));
                            state->resolvedOrder.push_back({});
                            state->newInputs.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
                        }
                    }

                    for (const std::string &existingId : state->initialOrder) {
                        if (!usedOccs.contains(QString::fromStdString(existingId))) {
                            state->toRemove.push_back(existingId);
                        }
                    }

                    auto finish = [this, state]() {
                        if (m_core.m_queueSession != nullptr
                            && m_core.m_queueSession->sourceKind() == QLatin1String("playlist")
                            && m_core.m_queueSession->sourcePlaylistCoreId() == state->targetPlaylist.coreId) {
                            m_core.m_queueSession->setBasePlaylistTracks(state->liveTracks);
                            m_core.m_queueSession->bumpPlaylistRevision();
                        }
                        notifyPlaylistsChanged();
                        if (*state->reply) {
                            (*state->reply)({
                                {QStringLiteral("playlist_id"), state->targetPlaylist.id},
                                {QStringLiteral("core_id"), state->targetPlaylist.coreId},
                                {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
                                {QStringLiteral("track_count"), static_cast<int>(state->liveTracks.size())},
                                {QStringLiteral("status"), m_core.ipcStatus()},
                            });
                        }
                    };

                    auto runReorder = [this, state, playlistCore, finish]() mutable {
                        std::vector<std::string> finalOrder;
                        finalOrder.reserve(static_cast<std::size_t>(state->resolvedOrder.size()));
                        for (const std::string &id : state->resolvedOrder) {
                            if (!id.empty()) finalOrder.push_back(id);
                        }
                        if (finalOrder.empty() || finalOrder == state->initialOrder) {
                            finish();
                            return;
                        }
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{ReorderPlaylistOccurrences{playlistCore, std::move(finalOrder)}}, {}},
                            [state, finish](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                finish();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    auto runAppend = [this, state, playlistCore, runReorder]() mutable {
                        if (state->newInputs.empty()) {
                            runReorder();
                            return;
                        }
                        AppendPlaylistOccurrences cmd;
                        cmd.playlist = playlistCore;
                        cmd.occurrences = std::move(state->newInputs);
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runReorder](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                std::size_t cursor = 0;
                                for (const int slot : state->newTrackIndices) {
                                    if (cursor < out->occurrenceIds.size() && slot >= 0 && slot < state->resolvedOrder.size()) {
                                        state->resolvedOrder[slot] = out->occurrenceIds[cursor++];
                                    }
                                }
                                runReorder();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    };

                    if (!state->toRemove.empty()) {
                        RemovePlaylistOccurrences cmd{playlistCore, std::move(state->toRemove)};
                        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                        const auto sent = m_core.m_catalogueOwner->submit(
                            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                            [state, runAppend](CoreResult<CoreCommandOutcome> out) mutable {
                                if (!out) {
                                    if (*state->reply) (*state->reply)(makeError(QString::fromStdString(out.error().detail)));
                                    return;
                                }
                                runAppend();
                            });
                        if (!sent && *state->reply) {
                            (*state->reply)(makeError(QString::fromStdString(sent.error().detail)));
                        }
                    } else {
                        runAppend();
                    }
                };

                QStringList missingLocalPaths;
                QVector<int> missingLocalIndices;
                for (int i = 0; i < static_cast<int>(liveQueue.size()); ++i) {
                    const Track &t = liveQueue.at(i);
                    if (!t.hasServiceSource() && !isExtensionMedia(t.path) && !t.path.isEmpty()
                        && (!t.localFile || !t.localCatalogue)) {
                        missingLocalPaths.push_back(t.path);
                        missingLocalIndices.push_back(i);
                    }
                }
                if (missingLocalPaths.isEmpty()) {
                    runCoreSync(std::move(liveQueue));
                } else {
                    auto *candCtx = new QObject(this);
                    ensureLibraryReader()->localPlaylistCandidates(
                        candCtx, 1, missingLocalPaths,
                        [candCtx, liveQueue = std::move(liveQueue), missingLocalIndices = std::move(missingLocalIndices),
                         runCoreSync = std::move(runCoreSync)](Async::Result<QVector<Track>> candRes) mutable {
                            candCtx->deleteLater();
                            if (candRes.ok() && candRes.value) {
                                QHash<QString, Track> byPath;
                                for (const Track &t : *candRes.value) {
                                    if (!t.path.isEmpty()) byPath.insert(t.path, t);
                                }
                                for (const int idx : missingLocalIndices) {
                                    auto it = byPath.constFind(liveQueue.at(idx).path);
                                    if (it != byPath.cend()) {
                                        if (!liveQueue[idx].localFile) liveQueue[idx].localFile = it->localFile;
                                        if (!liveQueue[idx].localCatalogue) liveQueue[idx].localCatalogue = it->localCatalogue;
                                    }
                                }
                            }
                            runCoreSync(std::move(liveQueue));
                        });
                }
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(playlistId);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }

    if (direction == QLatin1String("playlist_to_queue")) {
        const QVector<PlaylistItem> items = m_core.m_playlistDb->items(playlistId);
        QStringList paths;
        paths.reserve(items.size());
        for (const PlaylistItem &it : items) {
            if (!it.trackPath.isEmpty()) paths.push_back(it.trackPath);
        }
        const QVector<Track> resolved = m_core.m_database != nullptr
            ? m_core.m_database->tracksForPaths(paths)
            : QVector<Track>{};
        QVector<Track> tracks;
        tracks.reserve(items.size());
        for (qsizetype i = 0; i < items.size(); ++i) {
            const PlaylistItem &it = items.at(i);
            Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (t.path.isEmpty()) {
                t.path = it.trackPath;
                t.title = it.titleSnapshot;
                t.artistName = it.artistSnapshot;
                t.albumTitle = it.albumSnapshot;
                t.durationMs = it.durationMs;
            }
            if (!t.path.isEmpty()) tracks.push_back(std::move(t));
        }
        return applyPlaylistToQueue(pl, std::move(tracks), /*deferred=*/false);
    }

    // queue_to_playlist on Legacy store.
    const QVector<Track> liveQueue = m_core.m_player != nullptr ? m_core.m_player->queue() : QVector<Track>{};
    const bool isLinkedTarget = hasLinked && m_core.m_queueSession->sourcePlaylistId() == playlistId;
    if (isLinkedTarget) {
        if (!m_core.m_queueSession->applyTracksToBackingPlaylist(liveQueue, QStringLiteral("IPC sync"))) {
            return makeError(QStringLiteral("Failed to update playlist from queue"));
        }
    } else {
        const QVector<PlaylistItem> currentItems = m_core.m_playlistDb->items(playlistId);
        QHash<QString, QVector<qint64>> idsByPath;
        QSet<qint64> allCurrentIds;
        for (const PlaylistItem &item : currentItems) {
            allCurrentIds.insert(item.id);
            idsByPath[item.trackPath].push_back(item.id);
        }
        QHash<QString, int> cursorByPath;
        QSet<qint64> keptIds;
        QVector<qint64> desiredIds;
        desiredIds.reserve(liveQueue.size());
        for (const Track &t : liveQueue) {
            if (t.path.isEmpty()) continue;
            qint64 itemId = 0;
            const auto it = idsByPath.constFind(t.path);
            if (it != idsByPath.cend()) {
                int &cursor = cursorByPath[t.path];
                if (cursor < it.value().size()) {
                    itemId = it.value().at(cursor++);
                }
            }
            if (itemId <= 0) {
                itemId = m_core.m_playlistDb->addItem(playlistId, playlistItemFromTrack(t));
                if (itemId <= 0) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
            keptIds.insert(itemId);
            desiredIds.push_back(itemId);
        }
        for (const qint64 existingId : allCurrentIds) {
            if (!keptIds.contains(existingId)) {
                if (!m_core.m_playlistDb->removeItem(existingId)) {
                    return makeError(m_core.m_playlistDb->lastError());
                }
            }
        }
        if (!desiredIds.isEmpty() && !m_core.m_playlistDb->reorderItems(playlistId, desiredIds)) {
            return makeError(m_core.m_playlistDb->lastError());
        }
        notifyPlaylistsChanged();
    }
    return {
        {QStringLiteral("playlist_id"), pl.id},
        {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        {QStringLiteral("track_count"), static_cast<int>(liveQueue.size())},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleStopAfterSet(const QJsonObject &args)
{
    const QString kind = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    if (kind == QLatin1String("none") || kind.isEmpty()) {
        m_core.m_player->cancelStopAfter();
    } else if (kind == QLatin1String("minutes")) {
        const int value = args.value(QStringLiteral("value")).toInt(0);
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set minutes needs a positive \"value\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterMinutes(value);
    } else if (kind == QLatin1String("completions")) {
        const int value = args.value(QStringLiteral("value")).toInt(0);
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set completions needs a positive \"value\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterCompletions(value);
    } else {
        return makeError(QStringLiteral("stop-after-set \"kind\" must be none, minutes, or completions"),
                         QStringLiteral("invalid-request"));
    }
    return {{QStringLiteral("status"), m_core.ipcStatus()}};
}

QJsonObject RuntimeIpcV2::handleShufflePercent(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("library_percent")) && !args.contains(QStringLiteral("radio_percent"))) {
        return makeError(QStringLiteral("shuffle-percent needs \"library_percent\" and/or \"radio_percent\""),
                         QStringLiteral("invalid-request"));
    }
    if (args.contains(QStringLiteral("library_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("library_percent")).toInt(20), 0, 100);
        m_core.m_player->setLibraryShufflePercent(pct);
    }
    if (args.contains(QStringLiteral("radio_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("radio_percent")).toInt(80), 0, 100);
        m_core.m_player->setRadioShufflePercent(pct);
    }
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("library_shuffle_percent"), m_core.m_player->libraryShufflePercent()},
        {QStringLiteral("radio_shuffle_percent"), m_core.m_player->radioShufflePercent()},
    };
}

// ============================================================================
// 5. Playlists & Auto-saved Queue Snapshots
// ============================================================================

QJsonObject RuntimeIpcV2::handlePlaylistsList()
{
    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, std::nullopt, /*includeItems=*/false,
            [this, ctx, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlists read failed") : res.error.message));
                    return;
                }
                QJsonArray arr;
                for (const Playlist &pl : res.value->playlists) {
                    arr.append(playlistSummaryToJson(pl, 0, /*isCore=*/true));
                }
                reply({
                    {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
                    {QStringLiteral("playlists"), arr},
                });
            });
        return {};
    }

    QJsonArray arr;
    if (m_core.m_playlistDb != nullptr) {
        const QVector<Playlist> pls = m_core.m_playlistDb->playlists();
        QVector<qint64> ids;
        ids.reserve(pls.size());
        for (const Playlist &p : pls) ids.push_back(p.id);
        const auto itemsMap = m_core.m_playlistDb->itemsForPlaylists(ids);
        for (const Playlist &pl : pls) {
            qint64 totalMs = 0;
            for (const PlaylistItem &item : itemsMap.value(pl.id)) {
                totalMs += std::max<qint64>(0, item.durationMs);
            }
            arr.append(playlistSummaryToJson(pl, totalMs, /*isCore=*/false));
        }
    }
    return {
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("playlists"), arr},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistTracks(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("playlist-tracks requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [this, ctx, id, coreId, offset, limit, reply = std::move(reply)](Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                const auto items = res.value->items.value(found->id);
                qint64 totalMs = 0;
                for (const PlaylistItem &it : items) totalMs += std::max<qint64>(0, it.durationMs);
                const int total = static_cast<int>(items.size());
                const auto [start, end] = computeCollectionSlice(total, offset, limit);
                QJsonArray arr;
                for (int i = start; i < end; ++i) {
                    const PlaylistItem &it = items.at(i);
                    Track track = res.value->tracks.value(it.occurrenceId);
                    if (track.path.isEmpty()) {
                        track.path = it.trackPath;
                        track.title = it.titleSnapshot;
                        track.artistName = it.artistSnapshot;
                        track.albumTitle = it.albumSnapshot;
                        track.durationMs = it.durationMs;
                        track.rating0To100 = it.fileRating0To100;
                        track.effectiveRating0To100 = it.effectiveRating0To100;
                    }
                    arr.append(QJsonObject{
                        {QStringLiteral("item_id"), it.id},
                        {QStringLiteral("occurrence_id"), it.occurrenceId},
                        {QStringLiteral("ordinal"), it.ordinal},
                        {QStringLiteral("status"), playlistItemStatusName(it.status)},
                        {QStringLiteral("track"), serializeTrack(track)},
                    });
                }
                reply({
                    {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
                    {QStringLiteral("playlist"), playlistSummaryToJson(*found, totalMs, /*isCore=*/true)},
                    {QStringLiteral("total_count"), total},
                    {QStringLiteral("offset"), start},
                    {QStringLiteral("limit"), limit},
                    {QStringLiteral("has_more"), end < total},
                    {QStringLiteral("items"), arr},
                });
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) {
        return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    }
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    qint64 totalMs = 0;
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        totalMs += std::max<qint64>(0, it.durationMs);
        paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    const int total = static_cast<int>(items.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);
    QJsonArray arr;
    for (int i = start; i < end; ++i) {
        const PlaylistItem &it = items.at(i);
        Track track = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (track.path.isEmpty()) {
            track.path = it.trackPath;
            track.title = it.titleSnapshot;
            track.artistName = it.artistSnapshot;
            track.albumTitle = it.albumSnapshot;
            track.durationMs = it.durationMs;
            track.rating0To100 = it.fileRating0To100;
            track.effectiveRating0To100 = it.effectiveRating0To100;
        }
        arr.append(QJsonObject{
            {QStringLiteral("item_id"), it.id},
            {QStringLiteral("ordinal"), it.ordinal},
            {QStringLiteral("status"), playlistItemStatusName(it.status)},
            {QStringLiteral("track"), serializeTrack(track)},
        });
    }
    Playlist summary = pl;
    summary.itemCount = total;
    return {
        {QStringLiteral("revision"), static_cast<qint64>(m_playlistsRevision)},
        {QStringLiteral("playlist"), playlistSummaryToJson(summary, totalMs, /*isCore=*/false)},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("has_more"), end < total},
        {QStringLiteral("items"), arr},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistCreate(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-create needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }
    const QString comment = args.value(QStringLiteral("comment")).toString();
    QStringList paths;
    if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("paths")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) paths.append(v.toString());
        }
    }

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        auto submitCreate = [this, name, comment, sharedReply](const QVector<Track> &tracks) mutable {
            using namespace muzaiten::domain;
            CreatePlaylist cmd;
            cmd.name = name.toStdString();
            cmd.description = comment.toStdString();
            for (const Track &t : tracks) {
                cmd.occurrences.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
            }
            const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
            const auto sent = m_core.m_catalogueOwner->submit(
                this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                [this, name, comment, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                    if (!*sharedReply) return;
                    if (!out) {
                        (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                        return;
                    }
                    notifyPlaylistsChanged();
                    (*sharedReply)({
                        {QStringLiteral("core_id"), QString::fromStdString(out->playlistId.value_or(""))},
                        {QStringLiteral("name"), name},
                        {QStringLiteral("comment"), comment},
                        {QStringLiteral("added"), static_cast<int>(out->occurrenceIds.size())},
                        {QStringLiteral("is_core"), true},
                    });
                });
            if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        };
        if (paths.isEmpty()) {
            submitCreate({});
        } else {
            auto *ctx = new QObject(this);
            ensureLibraryReader()->localPlaylistCandidates(
                ctx, 1, paths,
                [ctx, submitCreate = std::move(submitCreate)](Async::Result<QVector<Track>> res) mutable {
                    ctx->deleteLater();
                    submitCreate(res.ok() && res.value ? *res.value : QVector<Track>{});
                });
        }
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const qint64 id = m_core.m_playlistDb->createPlaylist(name, comment);
    if (id == 0) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    int added = 0;
    if (!paths.isEmpty()) {
        const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
        QVector<PlaylistItem> items;
        items.reserve(paths.size());
        for (qsizetype i = 0; i < paths.size(); ++i) {
            Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
            if (t.path.isEmpty()) {
                t.path = QFileInfo(paths.at(i)).absoluteFilePath();
                t.title = QFileInfo(t.path).completeBaseName();
            }
            items.push_back(playlistItemFromTrack(t));
        }
        added = static_cast<int>(m_core.m_playlistDb->appendItems(id, items).size());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("comment"), comment},
        {QStringLiteral("added"), added},
        {QStringLiteral("is_core"), false},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistRename(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("playlist-rename needs a non-empty \"name\""), QStringLiteral("invalid-request"));
    }

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-rename in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.name = name.toStdString();
        if (args.contains(QStringLiteral("comment"))) {
            cmd.description = args.value(QStringLiteral("comment")).toString().toStdString();
        }
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, name, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("name"), name},
                    {QStringLiteral("renamed"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-rename requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->renamePlaylist(id, name)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    if (args.contains(QStringLiteral("comment"))) {
        m_core.m_playlistDb->setPlaylistComment(id, args.value(QStringLiteral("comment")).toString());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("name"), name},
        {QStringLiteral("renamed"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistDelete(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-delete in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        UpdatePlaylist cmd;
        cmd.playlist = coreId.toStdString();
        cmd.retire = true;
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("deleted"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-delete requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->deletePlaylist(id)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("deleted"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistAddItems(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-add-items in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        QStringList paths;
        if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
            for (const auto &v : args.value(QStringLiteral("paths")).toArray()) {
                if (v.isString() && !v.toString().isEmpty()) paths.append(v.toString());
            }
        }
        if (paths.isEmpty()) {
            return makeError(QStringLiteral("playlist-add-items requires a non-empty \"paths\" array"),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto *ctx = new QObject(this);
        ensureLibraryReader()->localPlaylistCandidates(
            ctx, 1, paths,
            [this, ctx, coreId, reply = std::move(reply)](Async::Result<QVector<Track>> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value || res.value->isEmpty()) {
                    reply(makeError(QStringLiteral("No valid library tracks found for supplied paths")));
                    return;
                }
                using namespace muzaiten::domain;
                AppendPlaylistOccurrences cmd;
                cmd.playlist = coreId.toStdString();
                for (const Track &t : *res.value) {
                    cmd.occurrences.push_back(LocalCatalogue::playlistInput(playlistItemFromTrack(t)));
                }
                const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
                auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
                const auto sent = m_core.m_catalogueOwner->submit(
                    this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
                    [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                        if (!*sharedReply) return;
                        if (!out) {
                            (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                            return;
                        }
                        QJsonArray occs;
                        for (const auto &o : out->occurrenceIds) occs.append(QString::fromStdString(o));
                        notifyPlaylistsChanged();
                        (*sharedReply)({
                            {QStringLiteral("core_id"), coreId},
                            {QStringLiteral("added"), static_cast<int>(out->occurrenceIds.size())},
                            {QStringLiteral("occurrence_ids"), occs},
                        });
                    });
                if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-add-items requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    QVector<Track> tracks;
    QString err;
    if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
    if (tracks.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));
    QVector<PlaylistItem> items;
    items.reserve(tracks.size());
    for (const Track &t : tracks) items.push_back(playlistItemFromTrack(t));
    const QVector<qint64> itemIds = m_core.m_playlistDb->appendItems(id, items);
    QJsonArray idsArr;
    for (const qint64 itemId : itemIds) idsArr.append(itemId);
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("added"), static_cast<int>(itemIds.size())},
        {QStringLiteral("item_ids"), idsArr},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistRemoveItems(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-remove-items in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        std::vector<std::string> occs;
        for (const auto &v : args.value(QStringLiteral("occurrence_ids")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) occs.push_back(v.toString().toStdString());
        }
        if (occs.empty()) {
            return makeError(QStringLiteral("playlist-remove-items in Core mode requires \"occurrence_ids\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        const int count = static_cast<int>(occs.size());
        RemovePlaylistOccurrences cmd{coreId.toStdString(), std::move(occs)};
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, count, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("removed"), count},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr) {
        return makeError(QStringLiteral("Playlist store is unavailable"));
    }
    const QJsonArray itemIds = args.value(QStringLiteral("item_ids")).toArray();
    if (itemIds.isEmpty()) {
        return makeError(QStringLiteral("playlist-remove-items requires \"item_ids\""), QStringLiteral("invalid-request"));
    }
    int removed = 0;
    for (const auto &v : itemIds) {
        const qint64 itemId = v.toInteger(0);
        if (itemId > 0 && m_core.m_playlistDb->removeItem(itemId)) {
            ++removed;
        }
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("removed"), removed},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistReorderItems(const QJsonObject &args)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();

    if (m_core.m_selectedHistory && m_core.m_catalogueOwner) {
        if (coreId.isEmpty()) {
            return makeError(QStringLiteral("playlist-reorder-items in Core mode requires \"core_id\""),
                             QStringLiteral("invalid-request"));
        }
        std::vector<std::string> order;
        for (const auto &v : args.value(QStringLiteral("occurrence_ids")).toArray()) {
            if (v.isString() && !v.toString().isEmpty()) order.push_back(v.toString().toStdString());
        }
        if (order.empty()) {
            return makeError(QStringLiteral("playlist-reorder-items in Core mode requires \"occurrence_ids\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        using namespace muzaiten::domain;
        ReorderPlaylistOccurrences cmd{coreId.toStdString(), std::move(order)};
        const auto cmdId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const auto sent = m_core.m_catalogueOwner->submit(
            this, CoreCommand{cmdId, PlaylistCommand{std::move(cmd)}, {}},
            [this, coreId, sharedReply](CoreResult<CoreCommandOutcome> out) mutable {
                if (!*sharedReply) return;
                if (!out) {
                    (*sharedReply)(makeError(QString::fromStdString(out.error().detail)));
                    return;
                }
                notifyPlaylistsChanged();
                (*sharedReply)({
                    {QStringLiteral("core_id"), coreId},
                    {QStringLiteral("reordered"), true},
                });
            });
        if (!sent && *sharedReply) (*sharedReply)(makeError(QString::fromStdString(sent.error().detail)));
        return {};
    }

    if (m_core.m_playlistDb == nullptr || id <= 0) {
        return makeError(QStringLiteral("playlist-reorder-items requires a valid \"id\""), QStringLiteral("invalid-request"));
    }
    QVector<qint64> ordered;
    for (const auto &v : args.value(QStringLiteral("item_ids")).toArray()) {
        const qint64 itemId = v.toInteger(0);
        if (itemId > 0) ordered.push_back(itemId);
    }
    if (ordered.isEmpty()) {
        return makeError(QStringLiteral("playlist-reorder-items requires a non-empty \"item_ids\" array"),
                         QStringLiteral("invalid-request"));
    }
    if (!m_core.m_playlistDb->reorderItems(id, ordered)) {
        return makeError(m_core.m_playlistDb->lastError());
    }
    notifyPlaylistsChanged();
    return {
        {QStringLiteral("id"), id},
        {QStringLiteral("reordered"), true},
    };
}

QJsonObject RuntimeIpcV2::handlePlaylistPlayOrEnqueue(const QJsonObject &args, bool play, const QString &effectiveActor)
{
    const qint64 id = args.value(QStringLiteral("id")).toInteger(0);
    const QString coreId = args.value(QStringLiteral("core_id")).toString();
    const int startIndex = args.value(QStringLiteral("index")).toInt(0);
    const bool playNext = args.value(QStringLiteral("play_next")).toBool(false);
    if (id <= 0 && coreId.isEmpty()) {
        return makeError(QStringLiteral("Playlist command requires \"id\" or \"core_id\""), QStringLiteral("invalid-request"));
    }

    auto applyTracks = [this, play, startIndex, playNext, effectiveActor](const Playlist &pl, QVector<Track> tracks) -> QJsonObject {
        if (tracks.isEmpty()) {
            return makeError(QStringLiteral("Playlist has no playable tracks"), QStringLiteral("empty-playlist"));
        }
        m_core.hydrateExtensionTracks(tracks);
        if (play) {
            const int idx = std::clamp(startIndex, 0, static_cast<int>(tracks.size()) - 1);
            QJsonObject receipt = m_core.submitQueueTracks(
                tracks, AppCore::QueuePlacement::Replace, true, idx, effectiveActor);
            if (!receipt.contains(QStringLiteral("error")) && m_core.m_queueSession != nullptr) {
                m_core.m_queueSession->setQueueIdentity(
                    QUuid::createUuid().toString(QUuid::WithoutBraces),
                    QStringLiteral("playlist"), pl.id, pl.name, pl.coreId);
                m_core.m_queueSession->setBasePlaylistTracks(
                    m_core.m_player != nullptr ? m_core.m_player->queue() : tracks);
                receipt.insert(QStringLiteral("status"), m_core.ipcStatus());
            }
            return receipt;
        }
        return m_core.submitQueueTracks(
            tracks, playNext ? AppCore::QueuePlacement::Next : AppCore::QueuePlacement::Append,
            false, 0, effectiveActor);
    };

    if (m_core.m_selectedHistory) {
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const std::optional<QString> targetCore = coreId.isEmpty() ? std::nullopt : std::optional<QString>(coreId);
        auto *ctx = new QObject(this);
        ensureLibraryReader()->corePlaylists(
            ctx, 1, targetCore, /*includeItems=*/true,
            [ctx, id, coreId, applyTracks = std::move(applyTracks), reply = std::move(reply)](
                Async::Result<LibraryReader::PlaylistSnapshot> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Playlist read failed") : res.error.message));
                    return;
                }
                const Playlist *found = nullptr;
                for (const Playlist &pl : res.value->playlists) {
                    if ((!coreId.isEmpty() && pl.coreId == coreId) || (id > 0 && pl.id == id)) {
                        found = &pl;
                        break;
                    }
                }
                if (!found) {
                    reply(makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found")));
                    return;
                }
                QVector<Track> tracks;
                for (const PlaylistItem &it : res.value->items.value(found->id)) {
                    const Track t = res.value->tracks.value(it.occurrenceId);
                    if (!t.path.isEmpty()) tracks.push_back(t);
                }
                reply(applyTracks(*found, std::move(tracks)));
            });
        return {};
    }

    if (m_core.m_playlistDb == nullptr) return makeError(QStringLiteral("Playlist store is unavailable"));
    const Playlist pl = m_core.m_playlistDb->playlist(id);
    if (pl.id == 0) return makeError(QStringLiteral("Playlist not found"), QStringLiteral("not-found"));
    const QVector<PlaylistItem> items = m_core.m_playlistDb->items(id);
    QStringList paths;
    paths.reserve(items.size());
    for (const PlaylistItem &it : items) {
        if (!it.trackPath.isEmpty()) paths.push_back(it.trackPath);
    }
    const QVector<Track> resolved = m_core.m_database ? m_core.m_database->tracksForPaths(paths) : QVector<Track>{};
    QVector<Track> playable;
    for (qsizetype i = 0; i < paths.size(); ++i) {
        Track t = (i < resolved.size() && !resolved.at(i).path.isEmpty()) ? resolved.at(i) : Track{};
        if (t.path.isEmpty() && QFileInfo::exists(paths.at(i))) {
            t.path = paths.at(i);
            t.title = QFileInfo(t.path).completeBaseName();
        }
        if (!t.path.isEmpty()) playable.push_back(std::move(t));
    }
    return applyTracks(pl, std::move(playable));
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotsList()
{
    const QJsonObject root = m_core.m_queueSession ? m_core.m_queueSession->loadQueueSnapshotsRoot() : QJsonObject{};
    QJsonArray savedArr;
    QJsonArray backlogArr;
    QJsonArray radioArr;
    QJsonArray allArr;
    QSet<QString> seenAutoIds;
    int ordinal = 1;

    const auto appendEntry = [&](const QJsonObject &snap, const QString &kind, QJsonArray &bucket, bool dedupeById) {
        if (snap.isEmpty()) return;
        const QString id = snap.value(QStringLiteral("id")).toString();
        if (dedupeById && !id.isEmpty()) {
            if (seenAutoIds.contains(id)) return;
            seenAutoIds.insert(id);
        }
        const QJsonObject entry = normalizeSnapshotEntry(snap, kind, ordinal++);
        bucket.append(entry);
        allArr.append(entry);
    };

    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("saved"), savedArr, /*dedupeById=*/false);
    }
    const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
    if (!previous.isEmpty()) {
        const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
        const QJsonObject obj = v.toObject();
        const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("regular"), backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio_backlog"), radioArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio"), radioArr, /*dedupeById=*/true);
    }
    return {
        {QStringLiteral("saved"), savedArr},
        {QStringLiteral("backlog"), backlogArr},
        {QStringLiteral("radio_backlog"), radioArr},
        {QStringLiteral("snapshots"), allArr},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotTracks(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-tracks requires \"key\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultSnapshotLimit, 0, kMaxCollectionLimit);

    const QJsonObject root = m_core.m_queueSession->loadQueueSnapshotsRoot();
    QJsonObject found;
    QString foundKind;
    int foundOrdinal = 1;
    int ordinal = 1;

    const auto matchesKey = [&key](const QJsonObject &snap) {
        if (snap.isEmpty()) return false;
        return snap.value(QStringLiteral("key")).toString() == key
            || snap.value(QStringLiteral("id")).toString() == key
            || compositeSnapshotKey(snap) == key;
    };
    const auto inspect = [&](const QJsonObject &snap, const QString &kind) -> bool {
        if (snap.isEmpty()) return false;
        const int curOrd = ordinal++;
        if (matchesKey(snap)) {
            found = snap;
            foundKind = kind;
            foundOrdinal = curOrd;
            return true;
        }
        return false;
    };

    bool matched = false;
    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        if (inspect(v.toObject(), QStringLiteral("saved"))) { matched = true; break; }
    }
    if (!matched) {
        const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
        if (!previous.isEmpty()) {
            const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            matched = inspect(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"));
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
            const QJsonObject obj = v.toObject();
            const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            if (inspect(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"))) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("regular"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio_backlog"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio"))) { matched = true; break; }
        }
    }
    if (!matched) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }

    const QJsonObject normalized = normalizeSnapshotEntry(found, foundKind, foundOrdinal);
    const QJsonArray rawTracks = found.value(QStringLiteral("tracks")).toArray();
    const int total = static_cast<int>(rawTracks.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);

    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(end - start));
    bool hasExtensionTracks = false;
    for (int i = start; i < end; ++i) {
        const QJsonObject obj = rawTracks.at(i).toObject();
        Track track = QueueSession::snapshotTrackFromJson(obj);
        if (track.durationMs <= 0 && obj.value(QStringLiteral("durationMs")).isDouble()) {
            track.durationMs = obj.value(QStringLiteral("durationMs")).toInteger(0);
        }
        if (track.hasServiceSource() || isExtensionMedia(track.path)) {
            hasExtensionTracks = true;
        }
        tracks.push_back(std::move(track));
    }
    if (hasExtensionTracks) {
        m_core.hydrateExtensionTracks(tracks);
    }

    QJsonArray tracksOut;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        tracksOut.append(serializeTrack(tracks.at(i), start + i));
    }
    return {
        {QStringLiteral("key"), normalized.value(QStringLiteral("key")).toString()},
        {QStringLiteral("name"), normalized.value(QStringLiteral("name")).toString()},
        {QStringLiteral("kind"), normalized.value(QStringLiteral("kind")).toString()},
        {QStringLiteral("saved_at"), normalized.value(QStringLiteral("saved_at"))},
        {QStringLiteral("current_index"), normalized.value(QStringLiteral("current_index"))},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("has_more"), end < total},
        {QStringLiteral("tracks"), tracksOut},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotRestore(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-restore requires \"key\""), QStringLiteral("invalid-request"));
    }
    const QJsonObject snap = m_core.m_queueSession->queueSnapshotByKey(key);
    if (snap.isEmpty()) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }
    const int playIndex = args.value(QStringLiteral("play_index")).toInt(0);
    m_core.m_queueSession->restoreSnapshot(snap, key, playIndex);
    return {
        {QStringLiteral("restored"), true},
        {QStringLiteral("key"), key},
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotSaveAs(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-save-as requires a non-empty \"name\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_player == nullptr || m_core.m_player->queue().isEmpty()) {
        return makeError(QStringLiteral("Queue is empty"), QStringLiteral("empty-queue"));
    }
    m_core.m_queueSession->saveCurrentQueueAs(name);
    return {
        {QStringLiteral("saved"), true},
        {QStringLiteral("name"), name},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotsRemove(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    QStringList keys;
    for (const auto &v : args.value(QStringLiteral("keys")).toArray()) {
        if (v.isString() && !v.toString().isEmpty()) keys.append(v.toString());
    }
    if (keys.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshots-remove requires a non-empty \"keys\" array"),
                         QStringLiteral("invalid-request"));
    }
    const int removed = m_core.m_queueSession->removeSnapshots(keys);
    return {{QStringLiteral("removed"), removed}};
}

// ============================================================================
// 6. Files
// ============================================================================

QJsonObject RuntimeIpcV2::handleFilesRoots()
{
    QJsonArray libraryRoots;
    QJsonArray linkRoots;
    if (m_core.m_database != nullptr) {
        for (const ScanRoot &r : m_core.m_database->scanRoots()) {
            libraryRoots.append(QJsonObject{
                {QStringLiteral("id"), r.id},
                {QStringLiteral("name"), r.name},
                {QStringLiteral("path"), r.path},
                {QStringLiteral("scan_enabled"), r.scanEnabled},
                {QStringLiteral("library_enabled"), r.libraryEnabled},
            });
        }
        for (const LinkRoot &lr : m_core.m_database->linkRoots()) {
            linkRoots.append(QJsonObject{
                {QStringLiteral("id"), lr.id},
                {QStringLiteral("name"), lr.name},
                {QStringLiteral("source_prefix"), lr.sourcePrefix},
                {QStringLiteral("target_prefix"), lr.targetPrefix},
                {QStringLiteral("priority"), lr.priority},
                {QStringLiteral("readable"), lr.readable},
                {QStringLiteral("writable"), lr.writable},
                {QStringLiteral("enabled"), lr.enabled},
            });
        }
    }
    return {
        {QStringLiteral("library_roots"), libraryRoots},
        {QStringLiteral("link_roots"), linkRoots},
        {QStringLiteral("home_dir"), QDir::homePath()},
    };
}

QJsonObject RuntimeIpcV2::handleFilesList(const QJsonObject &args)
{
    const QString modeRaw = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
    const QString mode = modeRaw.isEmpty() ? QStringLiteral("library") : modeRaw;
    if (mode != QLatin1String("library") && mode != QLatin1String("system")) {
        return makeError(QStringLiteral("files-list \"mode\" must be library or system"), QStringLiteral("invalid-request"));
    }
    QString directory = args.value(QStringLiteral("directory")).toString();
    if (!directory.isEmpty()) directory = QDir::cleanPath(directory);
    const QString sortKey = args.value(QStringLiteral("sort")).toString().trimmed().toLower();
    const bool descending = args.value(QStringLiteral("dir")).toString().trimmed().toLower() == QLatin1String("desc");
    const bool showUnsupported = args.value(QStringLiteral("show_unsupported")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultListLimit, 0, kMaxCollectionLimit);

    auto sortTracks = [sortKey, descending](QVector<Track> &tracks) {
        if (sortKey.isEmpty() || sortKey == QLatin1String("name")) {
            std::stable_sort(tracks.begin(), tracks.end(), [descending](const Track &a, const Track &b) {
                const int cmp = QString::localeAwareCompare(a.filename, b.filename);
                if (cmp != 0) return descending ? (cmp > 0) : (cmp < 0);
                return a.path < b.path;
            });
            return;
        }
        MusicSort::SortField field = MusicSort::SortField::FileName;
        if (sortKey == QLatin1String("title")) field = MusicSort::SortField::Title;
        else if (sortKey == QLatin1String("artist")) field = MusicSort::SortField::Artist;
        else if (sortKey == QLatin1String("album")) field = MusicSort::SortField::AlbumTitle;
        else if (sortKey == QLatin1String("duration")) field = MusicSort::SortField::Duration;
        else if (sortKey == QLatin1String("rating")) field = MusicSort::SortField::Rating;
        else if (sortKey == QLatin1String("size")) field = MusicSort::SortField::FileSize;
        else if (sortKey == QLatin1String("track")) field = MusicSort::SortField::TrackNumber;
        const auto cmp = MusicSort::makeComparator<Track>(
            field, descending ? MusicSort::SortDirection::Descending : MusicSort::SortDirection::Ascending, false);
        std::stable_sort(tracks.begin(), tracks.end(), cmp);
    };

    const auto computeParent = [](const QString &dir) -> QString {
        if (dir.isEmpty() || dir == QLatin1String("/")) return {};
        return QDir::cleanPath(QFileInfo(dir).absolutePath());
    };

    if (mode == QLatin1String("system")) {
        if (directory.isEmpty()) directory = QDir::homePath();
        const QFileInfo dirInfo(directory);
        if (!dirInfo.exists() || !dirInfo.isDir()) {
            return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
        }
        const QFileInfoList entries = QDir(directory).entryInfoList(
            QDir::Dirs | QDir::Files | QDir::Readable | QDir::NoDotAndDotDot,
            QDir::DirsFirst | QDir::Name);
        QJsonArray dirsArr;
        QJsonArray unsupportedArr;
        QStringList audioPaths;
        QHash<QString, QFileInfo> audioInfos;
        for (const QFileInfo &entry : entries) {
            if (entry.isSymLink()) continue;
            const QString absPath = QDir::cleanPath(entry.absoluteFilePath());
            if (entry.isDir()) {
                dirsArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.fileName()},
                    {QStringLiteral("path"), absPath},
                });
            } else if (LibraryScanner::isSupportedAudioFile(absPath)) {
                audioPaths.push_back(absPath);
                audioInfos.insert(absPath, entry);
            } else if (showUnsupported) {
                unsupportedArr.append(QJsonObject{
                    {QStringLiteral("name"), entry.fileName()},
                    {QStringLiteral("path"), absPath},
                    {QStringLiteral("size"), entry.size()},
                });
            }
        }
        QVector<Track> tracks;
        tracks.reserve(audioPaths.size());
        const QVector<Track> known = (m_core.m_database != nullptr && !audioPaths.isEmpty())
            ? m_core.m_database->tracksForPaths(audioPaths)
            : QVector<Track>{};
        for (qsizetype i = 0; i < audioPaths.size(); ++i) {
            Track t = (i < known.size() && !known.at(i).path.isEmpty()) ? known.at(i) : Track{};
            if (t.path.isEmpty()) {
                const QFileInfo info = audioInfos.value(audioPaths.at(i));
                t.path = audioPaths.at(i);
                t.parentDir = directory;
                t.filename = info.fileName();
                t.title = info.completeBaseName();
                t.fileSize = info.size();
                t.fileMtime = info.lastModified().toSecsSinceEpoch();
                t.codec = info.suffix().toLower();
            }
            tracks.push_back(std::move(t));
        }
        sortTracks(tracks);
        const int total = static_cast<int>(tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(tracks.at(i)));
        return {
            {QStringLiteral("mode"), QStringLiteral("system")},
            {QStringLiteral("directory"), directory},
            {QStringLiteral("parent_directory"), computeParent(directory)},
            {QStringLiteral("root_directories"), QJsonArray{}},
            {QStringLiteral("directories"), dirsArr},
            {QStringLiteral("total_count"), total},
            {QStringLiteral("offset"), start},
            {QStringLiteral("limit"), limit},
            {QStringLiteral("has_more"), end < total},
            {QStringLiteral("tracks"), tracksArr},
            {QStringLiteral("unsupported_files"), unsupportedArr},
        };
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto finishLibrary = [this, directory, computeParent, sortTracks, offset, limit, sharedReply](
                             LibraryReader::DirectoryRows rows) mutable {
        sortTracks(rows.tracks);
        QJsonArray dirsArr;
        for (const QString &d : rows.directories) {
            dirsArr.append(QJsonObject{
                {QStringLiteral("name"), QFileInfo(d).fileName().isEmpty() ? d : QFileInfo(d).fileName()},
                {QStringLiteral("path"), d},
            });
        }
        const int total = static_cast<int>(rows.tracks.size());
        const auto [start, end] = computeCollectionSlice(total, offset, limit);
        QJsonArray tracksArr;
        for (int i = start; i < end; ++i) tracksArr.append(serializeTrack(rows.tracks.at(i)));
        if (*sharedReply) {
            (*sharedReply)({
                {QStringLiteral("mode"), QStringLiteral("library")},
                {QStringLiteral("directory"), directory},
                {QStringLiteral("parent_directory"), computeParent(directory)},
                {QStringLiteral("root_directories"), QJsonArray::fromStringList(rows.rootDirectories)},
                {QStringLiteral("directories"), dirsArr},
                {QStringLiteral("total_count"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), end < total},
                {QStringLiteral("tracks"), tracksArr},
                {QStringLiteral("unsupported_files"), QJsonArray{}},
            });
        }
    };

    auto *reader = ensureLibraryReader();
    auto *ctx = new QObject(this);
    if (reader->readsLocalCatalogue()) {
        reader->localDirectory(ctx, 1, directory,
            [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
                ctx->deleteLater();
                if (!res.ok() || !res.value) {
                    if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                    return;
                }
                finishLibrary(std::move(*res.value));
            });
        return {};
    }

    reader->read(ctx, 1,
        [directory](LibraryReader::Stores &stores) -> LibraryReader::DirectoryRows {
            LibraryReader::DirectoryRows rows;
            rows.directories = stores.library.localLibraryDirectories(directory);
            if (!directory.isEmpty()) {
                rows.tracks = stores.library.tracksForDirectory(directory);
                if (rows.directories.isEmpty() && rows.tracks.isEmpty()) {
                    rows.rootDirectories = stores.library.localLibraryDirectories({});
                }
            }
            return rows;
        },
        [ctx, finishLibrary = std::move(finishLibrary), sharedReply](Async::Result<LibraryReader::DirectoryRows> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                if (*sharedReply) (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Directory listing failed") : res.error.message));
                return;
            }
            finishLibrary(std::move(*res.value));
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleFilesImportDirectory(const QJsonObject &args)
{
    const QString dir = args.value(QStringLiteral("directory")).toString().trimmed();
    if (dir.isEmpty()) {
        return makeError(QStringLiteral("files-import-directory requires \"directory\""), QStringLiteral("invalid-request"));
    }
    const QString cleaned = QDir::cleanPath(dir);
    if (!QFileInfo(cleaned).isDir()) {
        return makeError(QStringLiteral("Directory does not exist"), QStringLiteral("not-found"));
    }
    if (m_core.m_scanService == nullptr) {
        return makeError(QStringLiteral("Scan service is unavailable"));
    }
    m_core.m_scanService->startScan(cleaned, 0);
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("directory"), cleaned},
        {QStringLiteral("running"), m_core.m_scanService->running()},
    };
}

// ============================================================================
// 7. History & Scrobblers
// ============================================================================

QJsonObject RuntimeIpcV2::handleHistoryList(const QJsonObject &args)
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultHistoryLimit, 0, kMaxCollectionLimit);
    const QString filter = args.value(QStringLiteral("filter")).toString().trimmed();
    const QString destId = args.value(QStringLiteral("destination_id")).toString().trimmed();

    struct HistoryResult {
        int totalListens = 0;
        QList<ListenHistoryStore::HistoryRow> rows;
    };

    const bool hasFilter = !filter.isEmpty() || !destId.isEmpty();

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [filter, destId, offset, limit, hasFilter](LibraryReader::Stores &stores) -> HistoryResult {
            HistoryResult out;
            out.totalListens = stores.totalListens();
            if (out.totalListens <= 0) {
                return out;
            }
            if (!hasFilter) {
                const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
                if (end > start) {
                    out.rows = stores.historyRows(end - start, start);
                }
                return out;
            }
            const QList<ListenHistoryStore::HistoryRow> all = stores.historyRows(0, 0);
            QList<ListenHistoryStore::HistoryRow> filtered;
            for (const auto &row : all) {
                if (!destId.isEmpty() && !row.owedTo(destId)) continue;
                if (!filter.isEmpty()
                    && !row.track.title.contains(filter, Qt::CaseInsensitive)
                    && !row.track.artistName.contains(filter, Qt::CaseInsensitive)
                    && !row.track.albumTitle.contains(filter, Qt::CaseInsensitive)) {
                    continue;
                }
                filtered.push_back(row);
            }
            out.totalListens = static_cast<int>(filtered.size());
            const auto [start, end] = computeCollectionSlice(out.totalListens, offset, limit);
            for (int i = start; i < end; ++i) out.rows.push_back(filtered.at(i));
            return out;
        },
        [this, ctx, offset, limit, reply = std::move(reply)](Async::Result<HistoryResult> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History read failed") : res.error.message));
                return;
            }
            QJsonArray rowsArr;
            for (const auto &r : res.value->rows) {
                QJsonArray deliveries;
                for (const auto &d : r.deliveries) {
                    deliveries.append(QJsonObject{
                        {QStringLiteral("destination_id"), d.destinationId},
                        {QStringLiteral("sent"), d.sent},
                    });
                }
                QJsonObject rowObj{
                    {QStringLiteral("id"), r.id},
                    {QStringLiteral("listened_at_secs"), r.listenedAtSecs},
                    {QStringLiteral("time_known"), r.timeKnown},
                    {QStringLiteral("locally_recorded"), r.locallyRecorded},
                    {QStringLiteral("track"), serializeTrack(r.track)},
                    {QStringLiteral("deliveries"), deliveries},
                };
                if (!r.listenId.isEmpty()) rowObj.insert(QStringLiteral("listen_id"), r.listenId);
                rowsArr.append(std::move(rowObj));
            }
            const int total = res.value->totalListens;
            const int start = std::clamp(offset, 0, total);
            const int returned = static_cast<int>(rowsArr.size());
            reply({
                {QStringLiteral("total_listens"), total},
                {QStringLiteral("total"), total},
                {QStringLiteral("offset"), start},
                {QStringLiteral("limit"), limit},
                {QStringLiteral("has_more"), start + returned < total},
                {QStringLiteral("rows"), rowsArr},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleHistoryStats()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    struct StatsOut {
        int totalListens = 0;
        QJsonArray destArray;
    };
    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> StatsOut {
            StatsOut out;
            out.totalListens = stores.totalListens();
            for (const ScrobbleDestination &d : destinations.items) {
                out.destArray.append(QJsonObject{
                    {QStringLiteral("id"), d.id},
                    {QStringLiteral("name"), d.name},
                    {QStringLiteral("pending"), stores.deliveryCount(d.id, false)},
                    {QStringLiteral("sent"), stores.deliveryCount(d.id, true)},
                });
            }
            return out;
        },
        [ctx, reply = std::move(reply)](Async::Result<StatsOut> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("History stats failed") : res.error.message));
                return;
            }
            reply({
                {QStringLiteral("total_listens"), res.value->totalListens},
                {QStringLiteral("destinations"), res.value->destArray},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblersStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool offline = m_core.scrobbleOffline();
    const ScrobbleDestinationSet destinations = m_core.scrobbleDestinations();
    const AppCore::BackfillStatus bf = m_core.backfillStatus();

    auto *ctx = new QObject(this);
    ensureLibraryReader()->read(
        ctx, 1,
        [destinations](LibraryReader::Stores &stores) -> QJsonArray {
            QJsonArray arr;
            for (const ScrobbleDestination &d : destinations.items) {
                arr.append(QJsonObject{
                    {QStringLiteral("id"), d.id},
                    {QStringLiteral("type"),
                     d.type == ScrobbleDestination::Type::LastFm ? QStringLiteral("lastfm") : QStringLiteral("listenbrainz")},
                    {QStringLiteral("name"), d.name},
                    {QStringLiteral("api_root"), d.apiRoot},
                    {QStringLiteral("enabled"), d.enabled},
                    {QStringLiteral("reserved"), d.isReserved()},
                    {QStringLiteral("pending"), stores.deliveryCount(d.id, false)},
                    {QStringLiteral("sent"), stores.deliveryCount(d.id, true)},
                });
            }
            return arr;
        },
        [ctx, offline, bf, reply = std::move(reply)](Async::Result<QJsonArray> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Scrobblers status failed") : res.error.message));
                return;
            }
            reply({
                {QStringLiteral("offline"), offline},
                {QStringLiteral("destinations"), *res.value},
                {QStringLiteral("backfill"), QJsonObject{
                    {QStringLiteral("service"), bf.service},
                    {QStringLiteral("running"), bf.running},
                    {QStringLiteral("processed"), bf.processed},
                    {QStringLiteral("inserted"), bf.inserted},
                    {QStringLiteral("stored_total"), bf.storedTotal},
                    {QStringLiteral("reached_ts"), bf.reachedTs},
                    {QStringLiteral("total_listens"), bf.totalListens},
                    {QStringLiteral("message"), bf.lastMessage},
                }},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleScrobblersSetOffline(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("offline")).isBool()) {
        return makeError(QStringLiteral("scrobblers-set-offline needs boolean \"offline\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setScrobbleOffline(args.value(QStringLiteral("offline")).toBool());
    publishDomainEvent(QStringLiteral("scrobble"), {QStringLiteral("offline")}, {
        {QStringLiteral("offline"), m_core.scrobbleOffline()},
    });
    return {{QStringLiteral("offline"), m_core.scrobbleOffline()}};
}

// ============================================================================
// 8. Rating / Preference / Flags
// ============================================================================

QJsonObject RuntimeIpcV2::handleRateAlbum(const QJsonObject &args)
{
    const QString albumArtist = args.value(QStringLiteral("album_artist")).toString();
    const QString albumTitle = args.value(QStringLiteral("album_title")).toString();
    const QString releaseId = args.value(QStringLiteral("release")).toString();
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    int rating = -1;
    if (!clear) {
        rating = args.contains(QStringLiteral("rating"))
            ? args.value(QStringLiteral("rating")).toInt(-1)
            : args.value(QStringLiteral("rating0To100")).toInt(-1);
        if (rating < 0 || rating > 100) {
            return makeError(QStringLiteral("rate-album needs a rating in 0..100 or \"clear\": true"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (m_core.m_selectedHistory && m_core.m_ratingSyncService != nullptr) {
        if (releaseId.isEmpty() && (albumArtist.isEmpty() || albumTitle.isEmpty())) {
            return makeError(QStringLiteral("rate-album requires \"release\" or \"album_artist\" and \"album_title\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto submitRelease = [this, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](const QString &subject) mutable {
            if (subject.isEmpty()) {
                reply(makeError(QStringLiteral("No Core release found for this album"), QStringLiteral("not-found")));
                return;
            }
            m_core.m_ratingSyncService->editPersonalAnnotation(
                subject, {}, rating, std::nullopt,
                [this, subject, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](QString editId, QString error) mutable {
                    if (!error.isEmpty()) {
                        reply(makeError(error));
                        return;
                    }
                    ++m_libraryRevision;
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
                    reply({
                        {QStringLiteral("release"), subject},
                        {QStringLiteral("album_artist"), albumArtist},
                        {QStringLiteral("album_title"), albumTitle},
                        {QStringLiteral("rating"), clear ? Rating::unset : rating},
                        {QStringLiteral("cleared"), clear},
                        {QStringLiteral("edit_id"), editId},
                    });
                });
        };
        if (!releaseId.isEmpty()) {
            submitRelease(releaseId);
            return {};
        }
        LibraryReader::CatalogueQuery q;
        q.page = LibraryReader::CatalogueQuery::Page::Albums;
        q.artist = albumArtist;
        q.showPlaceholders = false;
        auto *ctx = new QObject(this);
        ensureLibraryReader()->localCatalogue(
            ctx, 1, std::move(q),
            [ctx, albumTitle, submitRelease = std::move(submitRelease)](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                ctx->deleteLater();
                QString matchedRelease;
                if (res.ok() && res.value) {
                    for (const Album &a : res.value->albums) {
                        if (a.title == albumTitle && a.browseId.startsWith(QLatin1String("release_"))) {
                            matchedRelease = a.browseId;
                            break;
                        }
                    }
                }
                submitRelease(matchedRelease);
            });
        return {};
    }

    if (albumArtist.isEmpty() || albumTitle.isEmpty()) {
        return makeError(QStringLiteral("rate-album requires \"album_artist\" and \"album_title\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) return makeError(QStringLiteral("Library database is unavailable"));
    const bool ok = clear
        ? m_core.m_database->clearUserAlbumRating(albumArtist, albumTitle)
        : m_core.m_database->setUserAlbumRating(albumArtist, albumTitle, rating);
    if (!ok) {
        return makeError(QStringLiteral("rate-album failed: %1").arg(m_core.m_database->lastError()));
    }
    ++m_libraryRevision;
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
    return {
        {QStringLiteral("album_artist"), albumArtist},
        {QStringLiteral("album_title"), albumTitle},
        {QStringLiteral("rating"), clear ? Rating::unset : rating},
        {QStringLiteral("cleared"), clear},
    };
}

QJsonObject RuntimeIpcV2::handleTrackFlagsGet(const QJsonObject &args)
{
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return {{QStringLiteral("flags"), QJsonObject{}}};
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto sources = m_core.radioSources();
    QVector<Track> tracks;
    QStringList requestedPaths;
    tracks.reserve(pathsArr.size());
    requestedPaths.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        requestedPaths.push_back(p);
        Track t = m_core.ipcPathTrack(sources, p);
        if (t.path.isEmpty()) t.path = p;
        tracks.push_back(std::move(t));
    }

    auto *ctx = new QObject(this);
    ensureLibraryReader()->trackFlags(
        ctx, 1, std::move(tracks),
        [ctx, requestedPaths = std::move(requestedPaths), reply = std::move(reply)](
            Async::Result<LibraryReader::TrackFlagBatch> res) mutable {
            ctx->deleteLater();
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Track flags lookup failed") : res.error.message));
                return;
            }
            QJsonObject flagsObj;
            for (const QString &p : requestedPaths) {
                const auto f = res.value->value(p);
                flagsObj.insert(p, QJsonObject{
                    {QStringLiteral("never_radio"), f.neverRadio},
                    {QStringLiteral("no_learn"), f.noLearn},
                });
            }
            reply({{QStringLiteral("flags"), flagsObj}});
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleTrackFlagsSet(const QJsonObject &args)
{
    const QString flag = args.value(QStringLiteral("flag")).toString().trimmed();
    if (flag != QLatin1String("never_radio") && flag != QLatin1String("no_learn")) {
        return makeError(QStringLiteral("track-flags-set \"flag\" must be never_radio or no_learn"),
                         QStringLiteral("invalid-request"));
    }
    if (!args.value(QStringLiteral("on")).isBool()) {
        return makeError(QStringLiteral("track-flags-set needs boolean \"on\""), QStringLiteral("invalid-request"));
    }
    const bool on = args.value(QStringLiteral("on")).toBool();
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return makeError(QStringLiteral("track-flags-set requires a non-empty \"paths\" array"),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    QVector<AppCore::TrackFlagEdit> edits;
    edits.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        AppCore::TrackFlagEdit edit;
        edit.path = p;
        edit.on = on;
        edits.push_back(std::move(edit));
    }

    m_core.setTrackFlagsForSongsAsync(
        flag, edits,
        [this, flag, on, reply = std::move(reply)](QVector<AppCore::TrackFlagEditResult> results) mutable {
            QJsonArray arr;
            for (const auto &r : results) {
                arr.append(QJsonObject{
                    {QStringLiteral("path"), r.path},
                    {QStringLiteral("ok"), r.ok},
                    {QStringLiteral("changed_paths"), QJsonArray::fromStringList(r.changedPaths)},
                });
            }
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("track_flags")});
            reply({
                {QStringLiteral("flag"), flag},
                {QStringLiteral("on"), on},
                {QStringLiteral("results"), arr},
            });
        });
    return {};
}

// ============================================================================
// 9. Extensions Catalogue
// ============================================================================

void RuntimeIpcV2::onClientDisconnected(quint64 clientId)
{
    if (clientId == 0) return;
    cancelClientSignIns(clientId);
    QVector<QUuid> toClose;
    for (auto it = m_catalogueRoutes.cbegin(); it != m_catalogueRoutes.cend(); ++it) {
        if (it.value().clientId == clientId) toClose.push_back(it.key());
    }
    for (const QUuid &routeId : toClose) {
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        if (m_core.m_extensions != nullptr) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}

void RuntimeIpcV2::closeAllCatalogueRoutes()
{
    const auto routes = m_catalogueRoutes.keys();
    m_catalogueRoutes.clear();
    m_closedCatalogueErrors.clear();
    if (m_core.m_extensions != nullptr) {
        for (const QUuid &routeId : routes) {
            m_core.m_extensions->closeCatalogueRoute(routeId);
        }
    }
}

QJsonObject RuntimeIpcV2::closedCatalogueRouteError(const QUuid &routeId)
{
    if (!routeId.isNull()) {
        if (const auto errIt = m_closedCatalogueErrors.find(routeId); errIt != m_closedCatalogueErrors.end()) {
            const Async::Error err = errIt.value();
            m_closedCatalogueErrors.erase(errIt);
            QJsonObject out = makeError(
                err.message.isEmpty() ? QStringLiteral("Catalogue route closed") : err.message,
                err.code.isEmpty() ? QStringLiteral("route_invalidated") : err.code);
            out.insert(QStringLiteral("route_closed"), true);
            return out;
        }
    }
    QJsonObject out = makeError(QStringLiteral("Unknown catalogue route"), QStringLiteral("not-found"));
    out.insert(QStringLiteral("route_closed"), true);
    return out;
}

void RuntimeIpcV2::onCatalogueUpdated(const ExtensionCatalogue::Update &update)
{
    auto it = m_catalogueRoutes.find(update.route);
    if (it == m_catalogueRoutes.end()) return;

    const auto evictRoute = [&](const QString &message, const QString &code) {
        if (update.route == m_openingCatalogueRoute) {
            Async::Error err;
            err.message = message;
            err.code = code;
            m_openingCatalogueError = std::move(err);
        }
        auto pending = std::exchange(it.value().pending, {});
        m_catalogueRoutes.erase(it);
        if (m_core.m_extensions != nullptr && m_core.m_extensions->hasCatalogueRoute(update.route)) {
            m_core.m_extensions->closeCatalogueRoute(update.route);
        }
        QJsonObject errObj = makeError(message, code);
        errObj.insert(QStringLiteral("route_closed"), true);
        if (!pending.isEmpty()) {
            for (auto &p : pending) {
                if (p.reply) p.reply(errObj);
            }
        } else if (update.route != m_openingCatalogueRoute) {
            if (m_closedCatalogueErrors.size() >= 32) m_closedCatalogueErrors.clear();
            Async::Error remembered;
            remembered.message = message;
            remembered.code = code;
            m_closedCatalogueErrors.insert(update.route, std::move(remembered));
        }
    };

    if (update.serial == 0) {
        evictRoute(QStringLiteral("Catalogue route invalidated"), QStringLiteral("route_invalidated"));
        return;
    }

    if (!update.reply.ok() || !update.reply.value) {
        const QString msg = update.reply.error.message.isEmpty()
            ? QStringLiteral("Catalogue query failed")
            : update.reply.error.message;
        const QString code = update.reply.error.code;
        const bool hostDropped = (m_core.m_extensions == nullptr)
            || !m_core.m_extensions->hasCatalogueRoute(update.route);
        if (hostDropped || isFatalCatalogueErrorCode(code)) {
            evictRoute(msg, code);
            return;
        }
    }

    CatalogueRouteState &route = it.value();

    if (update.reply.ok() && update.reply.value) {
        route.lastSession = update.reply.value->session;
        if (std::holds_alternative<ExtensionCatalogue::Page>(update.reply.value->content)) {
            route.lastPageSerial = update.serial;
            route.lastPageResult = *update.reply.value;
        } else {
            route.lastDetailSerial = update.serial;
            route.lastDetailResult = *update.reply.value;
        }
        if (!route.queuedBeforeSession.isEmpty() && m_core.m_extensions != nullptr) {
            auto queued = std::exchange(route.queuedBeforeSession, {});
            for (auto &q : queued) {
                if (!m_catalogueRoutes.contains(update.route)) break;
                m_core.m_extensions->queryCatalogueRoute(update.route, q.serial, std::move(q.query), q.accountPin);
            }
            it = m_catalogueRoutes.find(update.route);
            if (it == m_catalogueRoutes.end()) return;
        }
    }

    CatalogueRouteState &activeRoute = it.value();

    for (qsizetype i = 0; i < activeRoute.pending.size(); ++i) {
        if (activeRoute.pending.at(i).serial != update.serial) continue;
        auto pending = activeRoute.pending.takeAt(i);
        if (!pending.reply) return;
        if (update.reply.ok() && update.reply.value) {
            pending.reply(catalogueResultToJson(update.route, update.serial, *update.reply.value));
        } else {
            pending.reply(makeError(
                update.reply.error.message.isEmpty() ? QStringLiteral("Catalogue query failed") : update.reply.error.message,
                update.reply.error.code));
        }
        return;
    }

    if (update.serial == activeRoute.initialSerial && !activeRoute.initialConsumed) {
        activeRoute.cachedInitialUpdate = update;
    }
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueOpen(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString destination = args.value(QStringLiteral("destination")).toString().trimmed();
    if (extensionId.isEmpty() || destination.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-open requires \"extension_id\" and \"destination\""),
                         QStringLiteral("invalid-request"));
    }
    const QUuid routeId = QUuid::createUuid();
    CatalogueRouteState state;
    state.routeId = routeId;
    state.clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    state.extensionId = extensionId;
    state.destination = destination;
    state.nextSerial = 1;
    state.initialSerial = 1;
    m_catalogueRoutes.insert(routeId, std::move(state));

    m_openingCatalogueRoute = routeId;
    m_openingCatalogueError.reset();
    const auto resetOpening = qScopeGuard([this] {
        m_openingCatalogueRoute = {};
        m_openingCatalogueError.reset();
    });
    m_core.m_extensions->openCatalogueRoute(routeId, 1, extensionId, destination);
    if (!m_core.m_extensions->hasCatalogueRoute(routeId) || !m_catalogueRoutes.contains(routeId)) {
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        const QString msg = (m_openingCatalogueError && !m_openingCatalogueError->message.isEmpty())
            ? m_openingCatalogueError->message
            : QStringLiteral("Catalogue route could not be opened");
        const QString code = (m_openingCatalogueError && !m_openingCatalogueError->code.isEmpty())
            ? m_openingCatalogueError->code
            : QStringLiteral("extension_unavailable");
        return makeError(msg, code);
    }
    return {
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("serial"), 1},
        {QStringLiteral("extension_id"), extensionId},
        {QStringLiteral("destination"), destination},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueBrowse(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    CatalogueRouteState &route = it.value();
    const QString destination = args.contains(QStringLiteral("destination"))
        ? args.value(QStringLiteral("destination")).toString().trimmed()
        : route.destination;
    const QString cursorStr = args.value(QStringLiteral("cursor")).toString().trimmed();
    const QUuid cursor = cursorStr.isEmpty() ? QUuid{} : QUuid::fromString(cursorStr);
    const QString accountPin = args.value(QStringLiteral("account_pin")).toString().trimmed();

    if (cursor.isNull() && destination == route.destination && !route.initialConsumed) {
        route.initialConsumed = true;
        if (route.cachedInitialUpdate) {
            const auto update = std::exchange(route.cachedInitialUpdate, std::nullopt);
            if (update->reply.ok() && update->reply.value) {
                return catalogueResultToJson(update->route, update->serial, *update->reply.value);
            }
            return makeError(
                update->reply.error.message.isEmpty() ? QStringLiteral("Catalogue browse failed") : update->reply.error.message,
                update->reply.error.code);
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        route.pending.push_back({route.initialSerial, /*isDetail=*/false, std::move(reply)});
        return {};
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    route.initialConsumed = true;
    route.cachedInitialUpdate.reset();
    const quint64 serial = ++route.nextSerial;
    route.pending.push_back({serial, /*isDetail=*/false, std::move(reply)});
    if (destination != route.destination && cursor.isNull()) {
        route.destination = destination;
        route.lastSession.reset();
        route.queuedBeforeSession.clear();
        m_core.m_extensions->openCatalogueRoute(routeId, serial, route.extensionId, destination);
    } else if (!route.lastSession) {
        route.queuedBeforeSession.push_back({serial, ExtensionCatalogue::Browse{destination, cursor}, accountPin});
    } else {
        m_core.m_extensions->queryCatalogueRoute(routeId, serial, ExtensionCatalogue::Browse{destination, cursor}, accountPin);
    }
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueSearch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    const QString query = args.value(QStringLiteral("query")).toString();
    const QString cursorStr = args.value(QStringLiteral("cursor")).toString().trimmed();
    const QUuid cursor = cursorStr.isEmpty() ? QUuid{} : QUuid::fromString(cursorStr);
    const QString accountPin = args.value(QStringLiteral("account_pin")).toString().trimmed();

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    CatalogueRouteState &route = it.value();
    route.initialConsumed = true;
    route.cachedInitialUpdate.reset();
    const quint64 serial = ++route.nextSerial;
    route.pending.push_back({serial, /*isDetail=*/false, std::move(reply)});
    if (!route.lastSession) {
        route.queuedBeforeSession.push_back({serial, ExtensionCatalogue::Search{query, cursor}, accountPin});
    } else {
        m_core.m_extensions->queryCatalogueRoute(routeId, serial, ExtensionCatalogue::Search{query, cursor}, accountPin);
    }
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDetail(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    const QString service = args.value(QStringLiteral("service")).toString();
    const QString item = args.value(QStringLiteral("item")).toString();
    const QString key = args.value(QStringLiteral("key")).toString();
    const auto kind = parseSubjectKind(args.value(QStringLiteral("kind")).toString());
    if (key.isEmpty() || !kind) {
        return makeError(QStringLiteral("extension-catalogue-detail requires \"key\" and valid \"kind\""),
                         QStringLiteral("invalid-request"));
    }
    const QString cursorStr = args.value(QStringLiteral("cursor")).toString().trimmed();
    const QUuid cursor = cursorStr.isEmpty() ? QUuid{} : QUuid::fromString(cursorStr);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 50, 1, 200);
    const QString accountPin = args.value(QStringLiteral("account_pin")).toString().trimmed();

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    CatalogueRouteState &route = it.value();
    const quint64 serial = ++route.nextSerial;
    route.pending.push_back({serial, /*isDetail=*/true, std::move(reply)});
    ExtensionCatalogue::Detail detailQuery{{service, item, key}, *kind, cursor, limit};
    if (!route.lastSession) {
        route.queuedBeforeSession.push_back({serial, std::move(detailQuery), accountPin});
    } else {
        m_core.m_extensions->queryCatalogueRoute(routeId, serial, std::move(detailQuery), accountPin);
    }
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueClose(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    if (routeId.isNull()) {
        return makeError(QStringLiteral("extension-catalogue-close requires \"route_id\""), QStringLiteral("invalid-request"));
    }
    const bool detailOnly = args.value(QStringLiteral("detail_only")).toBool(false);
    if (detailOnly) {
        if (auto it = m_catalogueRoutes.find(routeId); it != m_catalogueRoutes.end()) {
            it->lastDetailResult.reset();
            it->lastDetailSerial = 0;
        }
        m_core.m_extensions->closeCatalogueDetail(routeId);
    } else {
        m_catalogueRoutes.remove(routeId);
        m_closedCatalogueErrors.remove(routeId);
        m_core.m_extensions->closeCatalogueRoute(routeId);
    }
    return {
        {QStringLiteral("closed"), true},
        {QStringLiteral("route_id"), routeId.toString(QUuid::WithoutBraces)},
        {QStringLiteral("detail_only"), detailOnly},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueAction(const QJsonObject &args)
{
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::ActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.index = args.value(QStringLiteral("index")).toInt(0);
    sel.subject = {
        args.value(QStringLiteral("service")).toString(),
        args.value(QStringLiteral("item")).toString(),
        args.value(QStringLiteral("key")).toString(),
    };
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();
    const QJsonObject input = args.value(QStringLiteral("input")).toObject();

    m_core.submitCatalogueAction(std::move(sel), input, std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionCatalogueDirectAction(const QJsonObject &args)
{
    const QUuid routeId = QUuid::fromString(args.value(QStringLiteral("route_id")).toString());
    auto it = m_catalogueRoutes.find(routeId);
    if (routeId.isNull() || it == m_catalogueRoutes.end()) {
        return closedCatalogueRouteError(routeId);
    }
    if (!it->lastSession) {
        return makeError(QStringLiteral("Catalogue route has no active session"), QStringLiteral("not-found"));
    }
    const QString action = args.value(QStringLiteral("action")).toString().trimmed();
    if (action.isEmpty()) {
        return makeError(QStringLiteral("extension-catalogue-direct-action requires \"action\""),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const bool detail = args.value(QStringLiteral("detail")).toBool(false);
    ExtensionCatalogue::DirectActionSelection sel;
    sel.route = routeId;
    sel.detail = detail;
    sel.serial = args.contains(QStringLiteral("serial"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
        : (detail ? it->lastDetailSerial : it->lastPageSerial);
    sel.session = *it->lastSession;
    sel.action = action;
    sel.startIndex = args.value(QStringLiteral("start_index")).toInt(0);
    sel.revision = args.contains(QStringLiteral("revision"))
        ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)))
        : m_core.m_player->queueRevision();

    const auto &cachedResult = detail ? it->lastDetailResult : it->lastPageResult;
    if (args.value(QStringLiteral("detail_root")).toBool(false) && detail && cachedResult) {
        if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
            sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(*rootItem, std::nullopt));
        }
    } else if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray() && cachedResult) {
        const QVector<ExtensionCatalogue::Item> *sourceItems = nullptr;
        if (detail) {
            sourceItems = &cachedResult->detailItems;
        } else if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content)) {
            sourceItems = &page->items;
        }
        if (sourceItems != nullptr) {
            for (const auto &v : args.value(QStringLiteral("rows")).toArray()) {
                const int row = v.toInt(-1);
                if (row >= 0 && row < sourceItems->size()) {
                    sel.items.push_back(ExtensionCatalogue::DirectActionItem::fromItem(sourceItems->at(row), row));
                }
            }
        }
    } else if (args.contains(QStringLiteral("items")) && args.value(QStringLiteral("items")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("items")).toArray()) {
            const QJsonObject obj = v.toObject();
            ExtensionCatalogue::DirectActionItem item;
            item.subject = {
                obj.value(QStringLiteral("service")).toString(),
                obj.value(QStringLiteral("item")).toString(),
                obj.value(QStringLiteral("key")).toString(),
            };
            if (obj.contains(QStringLiteral("row"))) item.row = obj.value(QStringLiteral("row")).toInt();
            sel.items.push_back(std::move(item));
        }
    }

    if (sel.action == QLatin1String("play_now") && args.value(QStringLiteral("with_continuation")).toBool(true) && cachedResult) {
        if (detail && !cachedResult->detailNext.isNull()) {
            if (const auto *rootItem = std::get_if<ExtensionCatalogue::Item>(&cachedResult->content)) {
                sel.continuationDetailRef = rootItem->source.ref;
                sel.continuationDetailKind = rootItem->kind;
                sel.continuationNext = cachedResult->detailNext;
                sel.continuationDynamic = cachedResult->detailDynamic;
            }
        } else if (!detail) {
            if (const auto *page = std::get_if<ExtensionCatalogue::Page>(&cachedResult->content); page && !page->next.isNull()) {
                sel.continuationDestination = it->destination;
                sel.continuationNext = page->next;
                sel.continuationDynamic = true;
            }
        }
    }

    m_core.submitDirectCatalogueAction(std::move(sel), std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountsList(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    if (extensionId.isEmpty()) {
        return makeError(QStringLiteral("extension-accounts-list requires \"extension_id\""),
                         QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.m_extensions->listAccounts(
        extensionId,
        [extensionId, reply = std::move(reply)](Async::Result<QVector<ExtensionAccountEntry>> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to list extension accounts")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            QJsonArray arr;
            for (const auto &acc : *res.value) {
                arr.append(QJsonObject{
                    {QStringLiteral("id"), acc.id},
                    {QStringLiteral("label"), acc.label},
                    {QStringLiteral("handle"), acc.handle},
                    {QStringLiteral("active"), acc.active},
                    {QStringLiteral("is_brand"), acc.isBrand},
                });
            }
            reply({
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("accounts"), arr},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleExtensionAccountSwitch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) return makeError(QStringLiteral("Extensions host is unavailable"));
    const QString extensionId = args.value(QStringLiteral("extension_id")).toString().trimmed();
    const QString accountId = args.value(QStringLiteral("account_id")).toString().trimmed();
    if (extensionId.isEmpty() || accountId.isEmpty()) {
        return makeError(QStringLiteral("extension-account-switch requires \"extension_id\" and \"account_id\""),
                         QStringLiteral("invalid-request"));
    }
    const QString label = args.value(QStringLiteral("label")).toString();
    const QString handle = args.value(QStringLiteral("handle")).toString();
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    m_core.m_extensions->switchAccount(
        extensionId, accountId, label, handle,
        [extensionId, accountId, reply = std::move(reply)](Async::Result<QJsonObject> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Failed to switch extension account")
                                                            : res.error.message,
                                res.error.code));
                return;
            }
            reply({
                {QStringLiteral("extension_id"), extensionId},
                {QStringLiteral("account_id"), accountId},
                {QStringLiteral("result"), *res.value},
            });
        });
    return {};
}

// ============================================================================
// 9b. Extension Sign-In & Secret Vault
// ============================================================================

void RuntimeIpcV2::cancelClientSignIns(quint64 clientId)
{
    if (clientId == 0) return;
    QVector<QPair<quint64, QString>> keys;
    for (auto it = m_clientSignInOwners.cbegin(); it != m_clientSignInOwners.cend(); ++it) {
        if (it.key().first == clientId) {
            keys.push_back(it.key());
        }
    }
    for (const auto &key : keys) {
        const QString owner = m_clientSignInOwners.take(key);
        if (m_core.m_extensions != nullptr && !owner.isEmpty()) {
            m_core.m_extensions->cancelSignIn(key.second, owner);
        }
    }
}

void RuntimeIpcV2::cancelAllSignIns()
{
    const auto owners = std::exchange(m_clientSignInOwners, {});
    if (m_core.m_extensions == nullptr) return;
    for (auto it = owners.cbegin(); it != owners.cend(); ++it) {
        if (!it.value().isEmpty()) {
            m_core.m_extensions->cancelSignIn(it.key().second, it.value());
        }
    }
}

QJsonObject RuntimeIpcV2::handleExtensionSignInBegin(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-begin requires \"id\""), QStringLiteral("invalid-request"));
    }

    const auto statuses = m_core.m_extensions->extensions();
    const auto extIt = std::ranges::find_if(statuses, [&](const ExtensionStatus &s) { return s.id == id; });
    if (extIt == statuses.end()) {
        return makeError(QStringLiteral("Unknown extension"), QStringLiteral("not-found"));
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QPair<quint64, QString> key{clientId, id};
    if (const auto existingOwner = m_clientSignInOwners.value(key); !existingOwner.isEmpty()) {
        const auto existingView = m_core.m_extensions->signInView(id, existingOwner);
        if (existingView.state == ExtensionSignIn::State::Pending) {
            return {
                {QStringLiteral("started"), false},
                {QStringLiteral("view"), serializeSignInView(id, existingView, /*hasSession=*/true)},
            };
        }
    }

    QString requestedConnId = args.value(QStringLiteral("connection_id")).toString().trimmed();
    if (requestedConnId.isEmpty()) {
        requestedConnId = args.value(QStringLiteral("connection")).toString().trimmed();
    }
    qint64 requestedGen = args.value(QStringLiteral("generation")).toInteger(0);
    if (requestedGen <= 0) {
        requestedGen = args.value(QStringLiteral("connection_generation")).toInteger(0);
    }

    std::optional<ExtensionConnectionRef> connRef;
    if (!requestedConnId.isEmpty()) {
        for (const auto &row : extIt->connections) {
            if (row.ref.id == requestedConnId
                && (requestedGen <= 0 || row.ref.generation == requestedGen)
                && row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
        if (!connRef) {
            for (const auto &row : extIt->connections) {
                if (row.ref.id == requestedConnId && (requestedGen <= 0 || row.ref.generation == requestedGen)) {
                    connRef = row.ref;
                    break;
                }
            }
        }
        if (!connRef && requestedGen > 0) {
            connRef = ExtensionConnectionRef{requestedConnId, requestedGen};
        }
    } else {
        for (const auto &row : extIt->connections) {
            if (row.connected && !row.retired) {
                connRef = row.ref;
                break;
            }
        }
    }

    if (!connRef) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    const QString owner = QStringLiteral("ipc:%1:%2")
        .arg(clientId)
        .arg(QUuid::createUuid().toString(QUuid::Id128));
    const bool started = m_core.m_extensions->beginSignIn(id, *connRef, owner);
    if (!started) {
        ExtensionSignIn::View unavailable;
        unavailable.state = ExtensionSignIn::State::Unavailable;
        unavailable.extensionName = extIt->name;
        unavailable.connectionId = connRef->id;
        return {
            {QStringLiteral("started"), false},
            {QStringLiteral("view"), serializeSignInView(id, unavailable, /*hasSession=*/true)},
        };
    }

    m_clientSignInOwners.insert(key, owner);
    return {
        {QStringLiteral("started"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInView(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-view requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return {{QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)}};
    }
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInAnswer(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-answer requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }

    QString value;
    const auto wipeValue = qScopeGuard([&value] { wipeQString(value); });
    if (args.contains(QStringLiteral("value"))) {
        if (!args.value(QStringLiteral("value")).isString()) {
            return makeError(QStringLiteral("extension-signin-answer \"value\" must be a string"),
                             QStringLiteral("invalid-request"));
        }
        value = args.value(QStringLiteral("value")).toString();
    } else if (args.value(QStringLiteral("fields")).isObject()) {
        const QJsonObject fields = args.value(QStringLiteral("fields")).toObject();
        if (fields.contains(QStringLiteral("value"))) {
            value = fields.value(QStringLiteral("value")).toString();
        } else if (fields.size() == 1) {
            value = fields.constBegin().value().toString();
        }
    }

    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }

    const auto currentView = m_core.m_extensions->signInView(id, owner);
    if (currentView.state != ExtensionSignIn::State::Pending || !currentView.prompt
        || currentView.prompt->ticket != ticket) {
        return makeError(QStringLiteral("Sign-in ticket is stale or inactive"), QStringLiteral("invalid-request"));
    }

    if (std::holds_alternative<ExtensionSignIn::MaskedInput>(currentView.prompt->form)
        && !ExtensionSignIn::validMaskedValue(value)) {
        return makeError(QStringLiteral("Enter valid text of at most 1,024 UTF-8 bytes."),
                         QStringLiteral("invalid-request"));
    }
    if (const auto *choose = std::get_if<ExtensionSignIn::Choose>(&currentView.prompt->form)) {
        const bool match = std::ranges::any_of(choose->options, [&value](const auto &opt) { return opt.id == value; });
        if (!match) {
            return makeError(QStringLiteral("Invalid sign-in choice"), QStringLiteral("invalid-request"));
        }
    }

    m_core.m_extensions->answerSignIn(id, owner, ticket, value);
    wipeQString(value);
    return {{QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)}};
}

QJsonObject RuntimeIpcV2::handleExtensionSignInLaunch(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    const QString ticket = args.value(QStringLiteral("ticket")).toString().trimmed();
    if (id.isEmpty() || ticket.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-launch requires \"id\" and \"ticket\""),
                         QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return makeError(QStringLiteral("No active sign-in for this extension"), QStringLiteral("not-found"));
    }
    const auto permit = m_core.m_extensions->prepareSignInLaunch(id, owner, ticket);
    if (!permit) {
        return makeError(QStringLiteral("Sign-in launch URL is unavailable for this ticket"),
                         QStringLiteral("unavailable"));
    }
    const QUrl url = permit->claim();
    if (!url.isValid() || url.isEmpty()) {
        return makeError(QStringLiteral("Sign-in launch permit expired or was already claimed"),
                         QStringLiteral("unavailable"));
    }
    const bool opened = args.contains(QStringLiteral("opened"))
        ? args.value(QStringLiteral("opened")).toBool(true)
        : true;
    m_core.m_extensions->signInLaunched(id, owner, ticket, opened);
    return {
        {QStringLiteral("url"), url.toString(QUrl::FullyEncoded)},
        {QStringLiteral("opened"), opened},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionSignInCancel(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const QString id = extensionIdFromArgs(args);
    if (id.isEmpty()) {
        return makeError(QStringLiteral("extension-signin-cancel requires \"id\""), QStringLiteral("invalid-request"));
    }
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    const QString owner = m_clientSignInOwners.value({clientId, id});
    if (owner.isEmpty()) {
        return {
            {QStringLiteral("cancelled"), false},
            {QStringLiteral("view"), serializeSignInView(id, {}, /*hasSession=*/false)},
        };
    }
    m_core.m_extensions->cancelSignIn(id, owner);
    return {
        {QStringLiteral("cancelled"), true},
        {QStringLiteral("view"), serializeSignInView(id, m_core.m_extensions->signInView(id, owner), /*hasSession=*/true)},
    };
}

QJsonObject RuntimeIpcV2::extensionVaultStatusJson() const
{
    const ExtensionSecretStatus status = m_core.m_extensions->secretStatus();
    const ExtensionSecrets::VaultState vault = m_core.m_extensions->secretVaultState();
    const bool vaultExists = m_core.m_extensions->secretVaultExists();
    bool keyringAvailable = true;
    if (status.backend == ExtensionSecretBackend::Keyring) {
        keyringAvailable = status.health == ExtensionSecretHealth::Unchecked
            || status.health == ExtensionSecretHealth::Ready
            || status.health == ExtensionSecretHealth::Locked;
    }
    const QString vaultDesc = vaultStateDescription(vault, status.backend, vaultExists);
    const QString description = status.backend == ExtensionSecretBackend::Passphrase
        ? vaultDesc
        : vaultStorageDescription(status);
    return {
        {QStringLiteral("backend"), vaultBackendRpcName(status.backend)},
        {QStringLiteral("backend_id"), extensionSecretBackendName(status.backend)},
        {QStringLiteral("secret_storage"), status.toJson()},
        {QStringLiteral("keyring_available"), keyringAvailable},
        {QStringLiteral("vault_exists"), vaultExists},
        {QStringLiteral("vault_unlocked"), vault.unlocked},
        {QStringLiteral("vault_opening"), vault.opening},
        {QStringLiteral("vault_result"), vaultResultName(vault.result)},
        {QStringLiteral("description"), description},
        {QStringLiteral("vault_description"), vaultDesc},
    };
}

QJsonObject RuntimeIpcV2::handleExtensionVaultStatus()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultSelectBackend(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const auto backend = parseVaultBackend(args.value(QStringLiteral("backend")).toString());
    if (!backend) {
        return makeError(QStringLiteral("extension-vault-select-backend requires \"backend\" of keyring, passphrase, or memory"),
                         QStringLiteral("invalid-request"));
    }
    if (!m_core.m_extensions->selectSecretBackend(*backend)) {
        return makeError(QStringLiteral("Could not save the credential storage choice."),
                         QStringLiteral("unavailable"));
    }
    publishDomainEvent(QStringLiteral("extensions"), {QStringLiteral("vault")});
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultOpen(const QJsonObject &args)
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    const bool create = args.value(QStringLiteral("create")).toBool(false);
    QString rawPassphrase = args.value(QStringLiteral("passphrase")).toString();
    const auto wipeRaw = qScopeGuard([&rawPassphrase] { wipeQString(rawPassphrase); });
    auto pass = ExtensionSecrets::passphrase(std::move(rawPassphrase));
    wipeQString(rawPassphrase);
    if (!pass) {
        return makeError(QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text."),
                         QStringLiteral("invalid-passphrase"));
    }
    m_core.m_extensions->openSecretVault(create, std::move(pass));
    return extensionVaultStatusJson();
}

QJsonObject RuntimeIpcV2::handleExtensionVaultLock()
{
    if (m_core.m_extensions == nullptr) {
        return makeError(QStringLiteral("Extensions host is unavailable"), QStringLiteral("unavailable"));
    }
    m_core.m_extensions->lockSecretVault();
    return extensionVaultStatusJson();
}

// ============================================================================
// 10. Radio
// ============================================================================

QJsonObject RuntimeIpcV2::radioStatusJson() const
{
    QJsonArray profilesArr;
    const QString activeProfile = m_core.activeRadioProfile().name;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        profilesArr.append(QJsonObject{
            {QStringLiteral("name"), p.name},
            {QStringLiteral("active"), p.name == activeProfile},
            {QStringLiteral("created_at"), p.createdAtUtc},
            {QStringLiteral("modified_at"), p.modifiedAtUtc},
        });
    }

    QJsonArray tasteSeedsArr;
    QMap<QString, TasteProfile> seeds;
    QString seedErr;
    if (TasteProfiles::load(&seeds, &seedErr)) {
        for (auto it = seeds.cbegin(); it != seeds.cend(); ++it) {
            tasteSeedsArr.append(it.key());
        }
    }

    QJsonArray seedPaths;
    for (const QString &p : m_core.m_radioSessionSeedPaths) {
        seedPaths.append(TrackJson::publicPath(p));
    }

    return {
        {QStringLiteral("active"), m_core.m_player != nullptr && m_core.m_player->radioActive()},
        {QStringLiteral("loading"), m_core.radioLoading()},
        {QStringLiteral("kind"), m_core.m_radioSessionKind},
        {QStringLiteral("seed"), QJsonObject{
            {QStringLiteral("path"), TrackJson::publicPath(m_core.m_radioSessionSeedPath)},
            {QStringLiteral("paths"), seedPaths},
            {QStringLiteral("artist"), m_core.m_radioSessionArtistName},
            {QStringLiteral("taste_seed"), m_core.activeTasteSeedName()},
        }},
        {QStringLiteral("exploration"), m_core.radioExploration()},
        {QStringLiteral("batch_size"), m_core.radioBatchSize()},
        {QStringLiteral("refill_threshold"), m_core.radioRefillThreshold()},
        {QStringLiteral("anchor_mode"), m_core.radioAnchorMode()},
        {QStringLiteral("adventurous"), m_core.radioAdventurous()},
        {QStringLiteral("active_profile"), activeProfile},
        {QStringLiteral("profiles"), profilesArr},
        {QStringLiteral("taste_seeds"), tasteSeedsArr},
    };
}

QJsonObject RuntimeIpcV2::handleRadioStatus()
{
    return radioStatusJson();
}

QJsonObject RuntimeIpcV2::handleRadioToggle(const QJsonObject &args)
{
    if (m_core.m_player != nullptr && m_core.m_player->radioActive()) {
        m_core.stopRadio();
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("stopped"));
        return out;
    }

    const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
    if (!artist.isEmpty()) {
        const bool accepted = m_core.startArtistRadio(artist);
        if (!accepted) {
            return makeError(QStringLiteral("Artist radio could not be started"), QStringLiteral("unknown-artist"));
        }
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("started"));
        return out;
    }

    QStringList seedPaths;
    if (args.contains(QStringLiteral("seed_paths")) && args.value(QStringLiteral("seed_paths")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("seed_paths")).toArray()) {
            const QString p = v.toString();
            if (!p.isEmpty()) seedPaths.append(p);
        }
    }
    if (seedPaths.isEmpty() && m_core.m_player != nullptr) {
        const QString cur = m_core.m_player->currentTrack().path;
        if (!cur.isEmpty()) seedPaths.append(cur);
    }
    if (seedPaths.isEmpty()) {
        return makeError(QStringLiteral("radio-toggle needs \"seed_paths\", \"artist\", or a current track"),
                         QStringLiteral("unavailable"));
    }
    const bool started = m_core.startRadio(seedPaths);
    if (!started) {
        return makeError(QStringLiteral("Radio could not be started from the supplied seed"),
                         QStringLiteral("unknown-track"));
    }
    QJsonObject out = radioStatusJson();
    out.insert(QStringLiteral("action"), QStringLiteral("started"));
    return out;
}

QJsonObject RuntimeIpcV2::handleRadioRefresh(const QJsonObject &args)
{
    if (m_core.m_player == nullptr) return makeError(QStringLiteral("Player is unavailable"));
    int targetRow = m_core.m_player->queueIndex();
    if (args.contains(QStringLiteral("occurrence_id"))) {
        const QString occ = args.value(QStringLiteral("occurrence_id")).toString();
        targetRow = m_core.m_player->indexOfOccurrence(occ);
        if (targetRow < 0) {
            return makeError(QStringLiteral("Target queue occurrence was not found"), QStringLiteral("not-found"));
        }
    } else if (args.contains(QStringLiteral("row"))) {
        targetRow = args.value(QStringLiteral("row")).toInt(-1);
    }
    if (targetRow < 0 || targetRow >= m_core.m_player->queue().size()) {
        return makeError(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
    }
    const bool refreshed = m_core.refreshRadioPicksBelow(targetRow);
    return {
        {QStringLiteral("refreshed"), refreshed},
        {QStringLiteral("row"), targetRow},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleRadioConfigSet(const QJsonObject &args)
{
    const bool persist = args.value(QStringLiteral("persist")).toBool(true);
    if (args.contains(QStringLiteral("exploration"))) {
        m_core.setRadioExploration(args.value(QStringLiteral("exploration")).toInt(m_core.radioExploration()), persist);
    }
    if (args.contains(QStringLiteral("batch_size"))) {
        m_core.setRadioBatchSize(args.value(QStringLiteral("batch_size")).toInt(m_core.radioBatchSize()));
    }
    if (args.contains(QStringLiteral("refill_threshold"))) {
        m_core.setRadioRefillThreshold(args.value(QStringLiteral("refill_threshold")).toInt(m_core.radioRefillThreshold()));
    }
    if (args.contains(QStringLiteral("anchor_mode"))) {
        m_core.setRadioAnchorMode(args.value(QStringLiteral("anchor_mode")).toString());
    }
    if (args.contains(QStringLiteral("adventurous"))) {
        m_core.setRadioAdventurous(args.value(QStringLiteral("adventurous")).toBool());
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("config")});
    return radioStatusJson();
}
