#pragma once

#include "core/AsyncResult.h"
#include "core/Track.h"
#include "extensions/ExtensionSettings.h"
#include "extensions/SecretTypes.h"
#include "extensions/ServiceTypes.h"
#include "native/Json.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct ExtensionActionField {
    std::string id, label;
    bool operator==(const ExtensionActionField &) const = default;
};
struct CatalogueInvocation {
    std::string outcome;
    std::vector<ExtensionActionField> fields;
    bool operator==(const CatalogueInvocation &) const = default;
};
struct ExtensionAction {
    std::string id, label, placement, input;
    std::optional<CatalogueInvocation> catalogue = {};
    bool operator==(const ExtensionAction &) const = default;
};
struct ExtensionDestination {
    std::string id, label;
    bool operator==(const ExtensionDestination &) const = default;
};
struct ExtensionStreamingCapacity {
    int peakLiveLeases = 2;
    int concurrentReads = 1;
    int minSpeculativeResolveIntervalMs = 0;
    int maxPrefetchDepth = 1;
    bool declared = false;
    muzaiten::native::Json toJson() const;
};
struct ExtensionConnectionRef {
    std::string id;
    std::int64_t generation = 0;
    bool operator==(const ExtensionConnectionRef &) const = default;
    muzaiten::native::Json toJson() const;
    static std::optional<ExtensionConnectionRef> read(const muzaiten::native::Json &object);
};
struct ExtensionWorkStatus {
    int active = 0;
    std::optional<int> pending, unknown;
    std::int64_t nextWakeMs = 0;
};
struct ExtensionArtworkDescriptor {
    std::string ref;
    std::optional<std::vector<std::uint8_t>> sha256;
    std::optional<int> width, height;
    bool provisional = false;
    bool operator==(const ExtensionArtworkDescriptor &) const = default;
    std::string sha256Hex() const;
    muzaiten::native::Json toJson() const;
    static std::optional<ExtensionArtworkDescriptor> parse(const muzaiten::native::Json &value);
};
struct ExtensionConnectionStatus {
    ExtensionConnectionRef ref;
    bool retired = false;
    bool connected = false;
    ExtensionWorkStatus work;
    std::string accountLabel;
    std::string accountHandle;
    std::optional<ExtensionArtworkDescriptor> accountAvatar;
};
struct ExtensionAccountEntry {
    std::string id;
    std::string label;
    std::string handle;
    bool active = false;
    bool isBrand = false;
    std::optional<ExtensionArtworkDescriptor> avatar;
    bool operator==(const ExtensionAccountEntry &) const = default;
};
struct ExtensionReadiness {
    enum class State { Ready, NeedsSignIn, Degraded, Unavailable };
    std::string capability;
    State state;
    std::optional<ExtensionConnectionRef> connection;
    std::string reason;
    static std::optional<State> parseState(std::string_view name);
};
std::string extensionReadinessName(ExtensionReadiness::State state);
bool extensionPositiveInteger(const muzaiten::native::Json &value, std::int64_t &out);
inline constexpr std::int64_t extensionSafeInteger = 9007199254740991LL;
struct ExtensionStatus {
    std::string releaseSource = "local", releaseTrust = "Unverified";
    std::string publisherFingerprint, remoteVersion, releaseHold, autoUpdateReason, failedVersion, rollbackReason, reviewDigest;
    bool autoUpdate = false, autoUpdateEligible = false;
    std::string id, name, version, publisher, executable;
    std::string recommendationLabel;
    std::vector<std::string> capabilities, optionalCapabilities, availableOptional, granted;
    std::vector<ExtensionReadiness> readiness;
    std::vector<ExtensionConnectionStatus> connections;
    enum class State { Disabled, NeedsApproval, NeedsUpdate, Stopped, Starting, Ready, NeedsSignIn, NeedsAttention, Crashed, Refused };
    State state = State::Disabled;
    std::string message;
    std::vector<ExtensionAction> actions;
    std::vector<ExtensionDestination> destinations;
    std::vector<ExtensionSettingDefinition> settings;
    std::vector<std::string> services;
    std::vector<ExtensionServiceItem> serviceItems;
    ExtensionStreamingCapacity streamingCapacity;
    std::int64_t outboxBacklog = 0;
    std::int64_t oldestUnackedMs = 0; // Unix time of the oldest retained event, zero when empty.
    std::string lastError;
    std::vector<std::string> missingRequirements;
    muzaiten::native::Json compatibilityJson() const;
    std::string compatibilityMessage() const;
    int diagnosticCount = 0;
    bool signInAvailable = false;
    bool updateAvailable = false;
    std::string cleanupError;
    std::size_t cleanupPending = 0, cleanupUnindexed = 0;
    std::optional<bool> capabilitiesChanged;
    std::string approvedVersion;
    std::string approvedFingerprint;
    std::string currentFingerprint;
    std::vector<std::string> previousOptionalGrants;
    std::vector<std::string> addedCapabilities;
    bool hasMigratableSession = false;
    std::string accountLabel;
    std::string accountHandle;
    std::optional<ExtensionArtworkDescriptor> accountAvatar;

    std::string primaryService() const { return services.empty() ? std::string{} : services.front(); }
    std::optional<ExtensionServiceItem> serviceItemFor(std::string_view subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem() const;
};
struct ActionResult {
    std::string kind;
    std::vector<Track> tracks;
    std::string message;
};
struct ExtensionPlaylistSummary {
    std::string id;
    std::string title;
    std::string revision;
    int itemCount = -1;
    bool editable = false;
};
struct ExtensionPlaylistList {
    std::vector<ExtensionPlaylistSummary> playlists;
    std::string nextCursor;
};
struct ExtensionPlaylistItem {
    std::string item;
    std::string occurrenceKey;
    Track track;
    std::optional<std::int64_t> addedAtMs;
};
struct ExtensionPlaylistDetail {
    std::string playlistId;
    std::string title;
    std::string revision;
    bool editable = false;
    std::vector<ExtensionPlaylistItem> items;
    std::string nextCursor;
    bool complete = false;
    std::string collectionKind;
    std::string ordering;
    std::vector<std::string> availableOrderings;
    int totalCount = -1;
};
struct ExtensionPlaylistDiffOp {
    std::string op; // "create", "rename", "add", "move_before", "remove", "set_ordering"
    std::string item;
    std::string occurrenceKey;
    std::string beforeOccurrenceKey;
    std::string afterOccurrenceKey;
    std::string title;
    std::string description;
    std::vector<std::string> items;
    std::string ordering;

    muzaiten::native::Json toJson() const
    {
        muzaiten::native::Json obj{{"op", op}};
        if (!ordering.empty()) obj["ordering"] = ordering;
        if (!item.empty()) obj["item"] = item;
        if (!occurrenceKey.empty()) obj["occurrence_key"] = occurrenceKey;
        if (!beforeOccurrenceKey.empty()) obj["before_occurrence_key"] = beforeOccurrenceKey;
        if (!afterOccurrenceKey.empty()) obj["after_occurrence_key"] = afterOccurrenceKey;
        if (!title.empty()) obj["title"] = title;
        if (!description.empty()) obj["description"] = description;
        if (!items.empty()) {
            obj["items"] = muzaiten::native::toJsonStringArray(items);
        }
        return obj;
    }
};
struct ExtensionPlaylistApplyResult {
    std::string playlistId;
    std::string revision;
    std::vector<std::pair<std::string, std::string>> occurrenceKeys;
};
struct ExtensionTrackFeedbackResult {
    std::string item;
    std::string feedback;
};
struct ExtensionRadioChip {
    std::string id;
    std::string label;
    bool active = false;
    bool operator==(const ExtensionRadioChip &) const = default;
};
struct ExtensionRadioSeed {
    std::string kind; // "item", "playlist", "artist", "mix", "track"
    std::string id;
    std::string title;
    std::string artist;
    std::string album;
    std::string isrc;
    std::int64_t durationMs = 0;

    muzaiten::native::Json toJson() const
    {
        muzaiten::native::Json obj{{"kind", kind}};
        if (!id.empty()) obj["id"] = id;
        if (kind == "track") {
            muzaiten::native::Json trackObj{{"title", title}};
            if (!artist.empty()) trackObj["artist"] = artist;
            if (!album.empty()) trackObj["album"] = album;
            if (!isrc.empty()) trackObj["isrc"] = isrc;
            if (durationMs > 0) trackObj["duration_ms"] = durationMs;
            obj["track"] = std::move(trackObj);
        }
        return obj;
    }
};
struct ExtensionRadioPage {
    std::string sessionId;
    std::string title;
    std::vector<Track> tracks;
    std::vector<ExtensionRadioChip> chips;
    std::string nextCursor;
    std::string accountPin;
};
std::string extensionStateName(ExtensionStatus::State state);
// An enabled extension keeps its actions available while its helper is idle;
// invoking one starts the helper. Disabled, unapproved, crashed and refused
// entries cannot run actions.
bool extensionCanInvokeActions(ExtensionStatus::State state);
muzaiten::native::Json extensionStatusJson(const ExtensionStatus &status);

// Return the validated process-scoped token from a media resolution reply.
std::string extensionLeaseToken(const muzaiten::native::Json &reply);
