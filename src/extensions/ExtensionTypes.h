#pragma once

#include "core/AsyncResult.h"
#include "core/JsonQt.h"
#include "core/Track.h"
#include "extensions/ExtensionSettings.h"
#include <QPair>
#include <QStringList>
#include <optional>

struct ExtensionActionField {
    QString id, label;
    bool operator==(const ExtensionActionField &) const = default;
};
struct CatalogueInvocation {
    QString outcome;
    QVector<ExtensionActionField> fields;
    bool operator==(const CatalogueInvocation &) const = default;
};
struct ExtensionAction {
    QString id, label, placement, input;
    std::optional<CatalogueInvocation> catalogue = {};
    bool operator==(const ExtensionAction &) const = default;
};
struct ExtensionDestination {
    QString id, label;
    bool operator==(const ExtensionDestination &) const = default;
};
struct ExtensionServiceItem {
    QString subjectKind;
    QString service;
    QString item;
    std::optional<bool> playable = std::nullopt;
    bool operator==(const ExtensionServiceItem &) const = default;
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
    QString id;
    qint64 generation = 0;
    bool operator==(const ExtensionConnectionRef &) const = default;
    muzaiten::native::Json toJson() const;
    static std::optional<ExtensionConnectionRef> read(const muzaiten::native::Json &object);
};
struct ExtensionWorkStatus {
    int active = 0;
    std::optional<int> pending, unknown;
    qint64 nextWakeMs = 0;
};
struct ExtensionArtworkDescriptor {
    QString ref;
    std::optional<QByteArray> sha256;
    std::optional<int> width, height;
    bool provisional = false;
    bool operator==(const ExtensionArtworkDescriptor &) const = default;
    QString sha256Hex() const;
    muzaiten::native::Json toJson() const;
    static std::optional<ExtensionArtworkDescriptor> parse(const muzaiten::native::Json &value);
};
struct ExtensionConnectionStatus {
    ExtensionConnectionRef ref;
    bool retired = false;
    bool connected = false;
    ExtensionWorkStatus work;
    QString accountLabel;
    QString accountHandle;
    std::optional<ExtensionArtworkDescriptor> accountAvatar;
};
struct ExtensionAccountEntry {
    QString id;
    QString label;
    QString handle;
    bool active = false;
    bool isBrand = false;
    std::optional<ExtensionArtworkDescriptor> avatar;
    bool operator==(const ExtensionAccountEntry &) const = default;
};
struct ExtensionReadiness {
    enum class State { Ready, NeedsSignIn, Degraded, Unavailable };
    QString capability;
    State state;
    std::optional<ExtensionConnectionRef> connection;
    QString reason;
    static std::optional<State> parseState(const QString &name);
};
QString extensionReadinessName(ExtensionReadiness::State state);
bool extensionPositiveInteger(const muzaiten::native::Json &value, qint64 &out);
inline constexpr qint64 extensionSafeInteger = 9007199254740991LL;
enum class ExtensionSecretBackend { Keyring = 0, SessionMemory = 1, Passphrase = 2 };
QString extensionSecretBackendName(ExtensionSecretBackend backend);
enum class ExtensionSecretHealth {
    Unchecked, Ready, Locked, Denied, Unavailable, ReadOnly, Damaged,
    Unsupported, AuthenticationFailed, WrongProfile
};
struct ExtensionSecretStatus {
    ExtensionSecretBackend backend = ExtensionSecretBackend::Keyring;
    ExtensionSecretHealth health = ExtensionSecretHealth::Unchecked;
    muzaiten::native::Json toJson() const;
};
struct ExtensionStatus {
    QString releaseSource = QStringLiteral("local"), releaseTrust = QStringLiteral("Unverified");
    QString publisherFingerprint, remoteVersion, releaseHold, autoUpdateReason, failedVersion, rollbackReason, reviewDigest;
    bool autoUpdate = false, autoUpdateEligible = false;
    QString id, name, version, publisher, executable;
    QString recommendationLabel;
    QStringList capabilities, optionalCapabilities, availableOptional, granted;
    QVector<ExtensionReadiness> readiness;
    QVector<ExtensionConnectionStatus> connections;
    enum class State { Disabled, NeedsApproval, NeedsUpdate, Stopped, Starting, Ready, NeedsSignIn, NeedsAttention, Crashed, Refused };
    State state = State::Disabled;
    QString message;
    QVector<ExtensionAction> actions;
    QVector<ExtensionDestination> destinations;
    QVector<ExtensionSettingDefinition> settings;
    QStringList services;
    QVector<ExtensionServiceItem> serviceItems;
    ExtensionStreamingCapacity streamingCapacity;
    qint64 outboxBacklog = 0;
    qint64 oldestUnackedMs = 0; // Unix time of the oldest retained event, zero when empty.
    QString lastError;
    QStringList missingRequirements;
    muzaiten::native::Json compatibilityJson() const;
    QString compatibilityMessage() const;
    int diagnosticCount = 0;
    bool signInAvailable = false;
    bool updateAvailable = false;
    QString cleanupError;
    qsizetype cleanupPending = 0, cleanupUnindexed = 0;
    std::optional<bool> capabilitiesChanged;
    QString approvedVersion;
    QByteArray approvedFingerprint;
    QByteArray currentFingerprint;
    QStringList previousOptionalGrants;
    QStringList addedCapabilities;
    bool hasMigratableSession = false;
    QString accountLabel;
    QString accountHandle;
    std::optional<ExtensionArtworkDescriptor> accountAvatar;

    QString primaryService() const { return services.isEmpty() ? QString{} : services.first(); }
    std::optional<ExtensionServiceItem> serviceItemFor(QStringView subjectKind) const;
    std::optional<ExtensionServiceItem> playableServiceItem() const;
};
struct ActionResult {
    QString kind;
    QVector<Track> tracks;
    QString message;
};
struct ExtensionPlaylistSummary {
    QString id;
    QString title;
    QString revision;
    int itemCount = -1;
    bool editable = false;
};
struct ExtensionPlaylistList {
    QVector<ExtensionPlaylistSummary> playlists;
    QString nextCursor;
};
struct ExtensionPlaylistItem {
    QString item;
    QString occurrenceKey;
    Track track;
    std::optional<qint64> addedAtMs;
};
struct ExtensionPlaylistDetail {
    QString playlistId;
    QString title;
    QString revision;
    bool editable = false;
    QVector<ExtensionPlaylistItem> items;
    QString nextCursor;
    bool complete = false;
    QString collectionKind;
    QString ordering;
    QStringList availableOrderings;
    int totalCount = -1;
};
struct ExtensionPlaylistDiffOp {
    QString op; // "create", "rename", "add", "move_before", "remove", "set_ordering"
    QString item;
    QString occurrenceKey;
    QString beforeOccurrenceKey;
    QString afterOccurrenceKey;
    QString title;
    QString description;
    QStringList items;
    QString ordering;

    muzaiten::native::Json toJson() const
    {
        namespace jsonqt = muzaiten::jsonqt;
        muzaiten::native::Json obj{{"op", jsonqt::jstr(op)}};
        if (!ordering.isEmpty()) obj["ordering"] = jsonqt::jstr(ordering);
        if (!item.isEmpty()) obj["item"] = jsonqt::jstr(item);
        if (!occurrenceKey.isEmpty()) obj["occurrence_key"] = jsonqt::jstr(occurrenceKey);
        if (!beforeOccurrenceKey.isEmpty()) obj["before_occurrence_key"] = jsonqt::jstr(beforeOccurrenceKey);
        if (!afterOccurrenceKey.isEmpty()) obj["after_occurrence_key"] = jsonqt::jstr(afterOccurrenceKey);
        if (!title.isEmpty()) obj["title"] = jsonqt::jstr(title);
        if (!description.isEmpty()) obj["description"] = jsonqt::jstr(description);
        if (!items.isEmpty()) {
            obj["items"] = jsonqt::toJsonStringArray(items);
        }
        return obj;
    }
};
struct ExtensionPlaylistApplyResult {
    QString playlistId;
    QString revision;
    QVector<QPair<QString, QString>> occurrenceKeys;
};
struct ExtensionTrackFeedbackResult {
    QString item;
    QString feedback;
};
struct ExtensionRadioChip {
    QString id;
    QString label;
    bool active = false;
    bool operator==(const ExtensionRadioChip &) const = default;
};
struct ExtensionRadioSeed {
    QString kind; // "item", "playlist", "artist", "mix", "track"
    QString id;
    QString title;
    QString artist;
    QString album;
    QString isrc;
    qint64 durationMs = 0;

    muzaiten::native::Json toJson() const
    {
        namespace jsonqt = muzaiten::jsonqt;
        muzaiten::native::Json obj{{"kind", jsonqt::jstr(kind)}};
        if (!id.isEmpty()) obj["id"] = jsonqt::jstr(id);
        if (kind == QStringLiteral("track")) {
            muzaiten::native::Json trackObj{{"title", jsonqt::jstr(title)}};
            if (!artist.isEmpty()) trackObj["artist"] = jsonqt::jstr(artist);
            if (!album.isEmpty()) trackObj["album"] = jsonqt::jstr(album);
            if (!isrc.isEmpty()) trackObj["isrc"] = jsonqt::jstr(isrc);
            if (durationMs > 0) trackObj["duration_ms"] = durationMs;
            obj["track"] = std::move(trackObj);
        }
        return obj;
    }
};
struct ExtensionRadioPage {
    QString sessionId;
    QString title;
    QVector<Track> tracks;
    QVector<ExtensionRadioChip> chips;
    QString nextCursor;
    QString accountPin;
};
QString extensionStateName(ExtensionStatus::State state);
// An enabled extension keeps its actions available while its helper is idle;
// invoking one starts the helper. Disabled, unapproved, crashed and refused
// entries cannot run actions.
bool extensionCanInvokeActions(ExtensionStatus::State state);
muzaiten::native::Json extensionStatusJson(const ExtensionStatus &status);

// Return the validated process-scoped token from a media resolution reply.
QString extensionLeaseToken(const muzaiten::native::Json &reply);
