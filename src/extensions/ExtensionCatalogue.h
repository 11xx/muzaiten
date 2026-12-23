#pragma once

#include "extensions/ExtensionTypes.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace ExtensionCatalogue {
inline const std::string capability = "catalogue";

// These values are part of the private Core observation coordinate.
enum class SubjectKind { Track = 0, Recording = 1, Release = 2, ReleaseGroup = 3,
                         Artist = 4, Work = 5, Playlist = 6, Genre = 7, Link = 8 };
enum class PrivacyClass { Public, Personal, Private, Unclassified };
enum class Playability { Unknown, Playable, Unplayable };
struct Absent {};
struct Null {};
template<typename T> using Fact = std::variant<Absent, Null, PrivacyClass, T>;
struct Credit {
    std::optional<Source> artist;
    std::string name;
    std::optional<std::string> join;
};
struct Role {
    std::optional<std::string> role, text;
};
struct Contributor {
    std::string name;
    std::optional<Source> artist;
    std::vector<Role> roles;
};
struct ReplayGain {
    std::string gainDb, peak;
};
struct Alternate {
    enum class Kind { Alias, Sort, Transliteration };
    std::string text;
    Kind kind = Kind::Alias;
    std::optional<std::string> locale, script;
};
struct Fields {
    Fact<std::string> name, title, released, originalReleased, version, copyright, country, language, script, mediumFormat;
    Fact<std::uint64_t> durationMs;
    Fact<bool> explicitContent;
    Fact<std::vector<Credit>> credits;
    Fact<std::vector<Contributor>> contributors;
    Fact<std::vector<std::string>> labels, genres, identifiers, catalogueNumbers, releaseTypes;
    Fact<ReplayGain> replayGain;
    Fact<std::vector<Alternate>> alternates;
};

struct Rendition {
    std::optional<std::string> codec;
    std::optional<std::uint64_t> bitDepth, sampleRateHz, channels, bitrateKbps;
};
struct Artwork {
    std::string ref;
    std::optional<std::vector<std::uint8_t>> sha256;
    std::optional<int> width, height;
    std::string handle;
    bool provisional = false;
    bool operator==(const Artwork &) const = default;
};
struct ReleaseSummary {
    std::string title;
    std::optional<Reference> ref;
    bool operator==(const ReleaseSummary &) const = default;
};
struct Listing {
    Source source;
    Playability playable = Playability::Unknown;
    Fact<std::string> form;
    Fact<std::vector<Rendition>> quality;
    std::vector<std::string> identifiers;
};
struct Item {
    Source source;
    SubjectKind kind = SubjectKind::Track;
    Fields fields;
    Fact<std::string> supplier;
    std::optional<Listing> listing;
    std::optional<Artwork> artwork;
    std::optional<ReleaseSummary> release;
    std::optional<int> trackNumber;
    std::optional<int> discNumber;
    std::string likeStatus;
    std::string occurrenceKey;
    std::optional<std::int64_t> addedAtMs;
    std::optional<bool> editable;

    [[nodiscard]] bool isTrackLike() const
    {
        return kind == SubjectKind::Track || kind == SubjectKind::Recording;
    }
    [[nodiscard]] bool isBatchWrapper() const
    {
        return source.ref.key.starts_with("batch:")
            || (listing && listing->source.ref.key.starts_with("batch:"));
    }
    [[nodiscard]] Playability playability() const
    {
        return listing ? listing->playable : Playability::Unknown;
    }
    [[nodiscard]] bool isDeliverable() const
    {
        return isTrackLike() && !isBatchWrapper() && listing.has_value()
            && !listing->source.ref.key.empty()
            && listing->playable != Playability::Unplayable;
    }
    [[nodiscard]] std::string deliveringKey() const
    {
        return listing ? listing->source.ref.key : std::string{};
    }
};

// Sources and descriptors in the result are scoped to this live account.
struct Session {
    std::string extension;
    std::string fingerprint;
    std::uint64_t processGeneration = 0;
    ExtensionConnectionRef connection;
    bool operator==(const Session &) const = default;
};
using Cursor = std::string;
struct Browse {
    std::string destination;
    Cursor cursor;
    bool operator==(const Browse &) const = default;
};
struct Search {
    std::string query;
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
    std::string text, target;
    Action action = Action::Unavailable;
    std::vector<int> rows;
    std::vector<Component> children;
    std::string subtitle;
    struct HeaderSubject { int row; bool cover; };
    std::optional<HeaderSubject> subject;
    int actionIndex = 0;
    int actionRow = -1;
    int rating = -1;
    std::string preference;
};
struct Presentation {
    enum class Mode { Flat, Layout, Fallback };
    Mode mode = Mode::Flat;
    std::vector<Component> components;
};
struct Page {
    std::vector<Item> items;
    Cursor next;
    std::optional<int> totalCount;
};
struct Result {
    Session session;
    std::variant<Page, Item> content;
    std::size_t retainedBytes = 0;
    Presentation presentation;
    std::vector<Item> detailItems;
    Cursor detailNext;
    std::optional<int> detailTotalCount;
    bool detailDynamic = false;
    std::string collectionKind = "unknown";
    std::string ordering;
};
using Reply = std::function<void(Async::Result<Result>)>;

struct DirectActionListing {
    Source source;
    std::vector<std::string> identifiers;
    bool operator==(const DirectActionListing &) const = default;
};

struct DirectActionItem {
    Reference subject;
    std::optional<std::size_t> row; // Page item index when !detail; detailItems index when detail (absent for detail root).
    std::optional<DirectActionListing> listing = {}; // Expected delivering listing identity when verifyListing is set.
    bool verifyListing = false;
    std::string occurrenceKey;
    std::optional<std::int64_t> addedAtMs;
    bool operator==(const DirectActionItem &) const = default;

    [[nodiscard]] static DirectActionItem fromItem(const Item &item, std::optional<std::size_t> row)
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
    std::string route;
    std::uint64_t serial = 0;
    bool detail = false;
    Session session;
    std::vector<DirectActionItem> items;
    std::string action; // "play_now", "play_next", "enqueue", or manifest catalogue action id
    std::uint64_t revision = 0;
    int startIndex = 0;
    std::string continuationDestination;
    std::optional<Reference> continuationDetailRef;
    SubjectKind continuationDetailKind = SubjectKind::Playlist;
    Cursor continuationNext;
    int continuationLimit = 50;
    bool continuationDynamic = false;
    std::string collectionKind = "unknown";
    std::string ordering;
    std::string continuationSearch;
};

struct ActionSelection {
    std::string route;
    std::uint64_t serial;
    bool detail;
    Session session;
    int index;
    Reference subject;
    std::uint64_t revision;
};

struct CheckedAction {
    Component component;
    Item item;
    std::optional<CatalogueInvocation> invocation;
};
using ActionReply = std::function<void(muzaiten::native::Json)>;

// A serial of zero invalidates the whole route, including results already shown.
struct Update {
    std::string route;
    std::uint64_t serial = 0;
    Async::Result<Result> reply;
    // The reply contains a page delta. Absolute selections use this checked prefix.
    std::optional<Result> accumulated = {};
};
} // namespace ExtensionCatalogue
