#pragma once

#include "extensions/ExtensionTypes.h"
#include <QUuid>
#include <functional>
#include <variant>

namespace ExtensionCatalogue {
inline const QString capability = QStringLiteral("catalogue");

// These values are part of the private Core observation coordinate.
enum class SubjectKind { Track = 0, Recording = 1, Release = 2, ReleaseGroup = 3,
                         Artist = 4, Work = 5, Playlist = 6, Genre = 7, Link = 8 };
enum class ReportedScope { Unspecified, Account, Public };
enum class PrivacyClass { Public, Personal, Private, Unclassified };
enum class Playability { Unknown, Playable, Unplayable };
struct Absent {};
struct Null {};
template<typename T> using Fact = std::variant<Absent, Null, PrivacyClass, T>;

using Reference = EntityReference;
struct Source {
    Reference ref;
    ReportedScope reportedScope = ReportedScope::Unspecified;
    bool operator==(const Source &) const = default;
};
struct Credit {
    std::optional<Source> artist;
    QString name;
    std::optional<QString> join;
};
struct Role {
    std::optional<QString> role, text;
};
struct Contributor {
    QString name;
    std::optional<Source> artist;
    QVector<Role> roles;
};
struct ReplayGain {
    QString gainDb, peak;
};
struct Alternate {
    enum class Kind { Alias, Sort, Transliteration };
    QString text;
    Kind kind = Kind::Alias;
    std::optional<QString> locale, script;
};
struct Fields {
    Fact<QString> name, title, released, originalReleased, version, copyright, country, language, script, mediumFormat;
    Fact<quint64> durationMs;
    Fact<bool> explicitContent;
    Fact<QVector<Credit>> credits;
    Fact<QVector<Contributor>> contributors;
    Fact<QVector<QString>> labels, genres, identifiers, catalogueNumbers, releaseTypes;
    Fact<ReplayGain> replayGain;
    Fact<QVector<Alternate>> alternates;
};

struct Rendition {
    std::optional<QString> codec;
    std::optional<quint64> bitDepth, sampleRateHz, channels, bitrateKbps;
};
struct Artwork {
    QString ref;
    std::optional<QByteArray> sha256;
    std::optional<int> width, height;
    QUuid handle;
    bool provisional = false;
    bool operator==(const Artwork &) const = default;
};
struct ReleaseSummary {
    QString title;
    std::optional<Reference> ref;
    bool operator==(const ReleaseSummary &) const = default;
};
struct Listing {
    Source source;
    Playability playable = Playability::Unknown;
    Fact<QString> form;
    Fact<QVector<Rendition>> quality;
    QVector<QString> identifiers;
};
struct Item {
    Source source;
    SubjectKind kind = SubjectKind::Track;
    Fields fields;
    Fact<QString> supplier;
    std::optional<Listing> listing;
    std::optional<Artwork> artwork;
    std::optional<ReleaseSummary> release;
    std::optional<int> trackNumber;
    std::optional<int> discNumber;
    QString likeStatus;
    QString occurrenceKey;
    std::optional<qint64> addedAtMs;
    std::optional<bool> editable;

    [[nodiscard]] bool isTrackLike() const
    {
        return kind == SubjectKind::Track || kind == SubjectKind::Recording;
    }
    [[nodiscard]] bool isBatchWrapper() const
    {
        return source.ref.key.startsWith(QLatin1String("batch:"))
            || (listing && listing->source.ref.key.startsWith(QLatin1String("batch:")));
    }
    [[nodiscard]] Playability playability() const
    {
        return listing ? listing->playable : Playability::Unknown;
    }
    [[nodiscard]] bool isDeliverable() const
    {
        return isTrackLike() && !isBatchWrapper() && listing.has_value()
            && !listing->source.ref.key.isEmpty()
            && listing->playable != Playability::Unplayable;
    }
    [[nodiscard]] QString deliveringKey() const
    {
        return listing ? listing->source.ref.key : QString{};
    }
};

// Sources and descriptors in the result are scoped to this live account.
struct Session {
    QString extension;
    QByteArray fingerprint;
    quint64 processGeneration = 0;
    ExtensionConnectionRef connection;
    bool operator==(const Session &) const = default;
};
using Cursor = QUuid;
struct Browse {
    QString destination;
    Cursor cursor;
    bool operator==(const Browse &) const = default;
};
struct Search {
    QString query;
    Cursor cursor;
    bool operator==(const Search &) const = default;
};
struct Detail {
    Reference ref;
    SubjectKind kind;
    Cursor cursor = {};
    int limit = 50;
    bool refresh = false;
    bool operator==(const Detail &) const = default;
};
using Query = std::variant<Browse, Search, Detail>;

struct Component {
    enum class Kind { Group, Heading, Header, Text, List, Grid, Action };
    enum class Action { OpenDestination, Search, Enqueue, PlayNext, PlayNow, Rate, Prefer, Invoke, Unavailable };
    Kind kind = Kind::Text;
    QString text, target;
    Action action = Action::Unavailable;
    QVector<int> rows;
    QVector<Component> children;
    QString subtitle;
    struct HeaderSubject { int row; bool cover; };
    std::optional<HeaderSubject> subject;
    int actionIndex = 0;
    int actionRow = -1;
    int rating = -1;
    QString preference;
};
struct Presentation {
    enum class Mode { Flat, Layout, Fallback };
    Mode mode = Mode::Flat;
    QVector<Component> components;
};
struct Page {
    QVector<Item> items;
    Cursor next;
    std::optional<int> totalCount;
};
struct Result {
    Session session;
    std::variant<Page, Item> content;
    qsizetype retainedBytes = 0;
    Presentation presentation;
    QVector<Item> detailItems;
    Cursor detailNext;
    std::optional<int> detailTotalCount;
    bool detailDynamic = false;
    QString collectionKind = QStringLiteral("unknown");
    QString ordering;
};
using Reply = std::function<void(Async::Result<Result>)>;

struct DirectActionListing {
    Source source;
    QVector<QString> identifiers;
    bool operator==(const DirectActionListing &) const = default;
};

struct DirectActionItem {
    Reference subject;
    std::optional<qsizetype> row; // Page item index when !detail; detailItems index when detail (absent for detail root).
    std::optional<DirectActionListing> listing = {}; // Expected delivering listing identity when verifyListing is set.
    bool verifyListing = false;
    QString occurrenceKey;
    std::optional<qint64> addedAtMs;
    bool operator==(const DirectActionItem &) const = default;

    [[nodiscard]] static DirectActionItem fromItem(const Item &item, std::optional<qsizetype> row)
    {
        DirectActionItem entry;
        entry.subject = item.source.ref;
        entry.row = row;
        entry.verifyListing = true;
        entry.occurrenceKey = item.occurrenceKey;
        entry.addedAtMs = item.addedAtMs;
        if (item.listing) {
            entry.listing = DirectActionListing{item.listing->source, item.listing->identifiers};
        }
        return entry;
    }
};

struct DirectActionSelection {
    QUuid route;
    quint64 serial = 0;
    bool detail = false;
    Session session;
    QVector<DirectActionItem> items;
    QString action; // "play_now", "play_next", "enqueue", or manifest catalogue action id
    quint64 revision = 0;
    int startIndex = 0;
    QString continuationDestination;
    std::optional<Reference> continuationDetailRef;
    SubjectKind continuationDetailKind = SubjectKind::Playlist;
    Cursor continuationNext;
    int continuationLimit = 50;
    bool continuationDynamic = false;
    QString collectionKind = QStringLiteral("unknown");
    QString ordering;
    QString continuationSearch;
};

struct ActionSelection {
    QUuid route;
    quint64 serial;
    bool detail;
    Session session;
    int index;
    Reference subject;
    quint64 revision;
};

struct CheckedAction {
    Component component;
    Item item;
    std::optional<CatalogueInvocation> invocation;
};
using ActionReply = std::function<void(QJsonObject)>;

// A serial of zero invalidates the whole route, including results already shown.
struct Update {
    QUuid route;
    quint64 serial = 0;
    Async::Result<Result> reply;
    // The reply contains a page delta. Absolute selections use this checked prefix.
    std::optional<Result> accumulated = {};
};
}
Q_DECLARE_METATYPE(ExtensionCatalogue::Update)
