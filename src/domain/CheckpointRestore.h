#pragma once

#include "app/AppPaths.h"
#include "domain/Checkpoint.h"
#include "domain/CoreViews.h"

namespace muzaiten::domain {

enum class ListenerReconciliation {
    None,
    Link,
    KeepSeparate,
};

struct RestoreCheckpoint {
    std::filesystem::path source, destination;
    CheckpointLineage lineage;
    musicdata::BundleRecoveryPoint point;
    std::string operation, listener;
    bool acceptPrefix = false;
    // The last generation that the accepted prefix leaves out, when the caller named it.
    std::optional<std::string> omittedThrough = std::nullopt;
};

struct CheckpointRestoreOutcome {
    std::string operation, listener;
    CheckpointLineage source, installed;
    musicdata::BundleRecoveryPoint point;
    bool replayed = false;
};

struct PreviewCheckpointRestore {
    std::filesystem::path source, destination;
    CheckpointLineage lineage;
    musicdata::BundleRecoveryPoint point;
    std::string priorGeneration;
    std::string listener;
    bool acceptPrefix = false;
    std::optional<AppPaths::Profile> targetProfile = std::nullopt;
};

struct RestoreListenerSummary {
    std::string listener;
    std::string role;
    std::uint64_t ratings = 0;
    std::uint64_t preferences = 0;
    std::uint64_t listens = 0;
};

struct RestoreRatingPreview {
    std::string subject;
    PersonalState localState = PersonalState::Unobserved;
    std::optional<unsigned> localScore;
    PersonalState sourceState = PersonalState::Unobserved;
    std::optional<unsigned> sourceScore;
    PersonalState linkedActiveState = PersonalState::Unobserved;
    std::optional<unsigned> linkedActiveScore;
    RatingReason linkedReason = RatingReason::None;
    bool linkedConflict = false;
    std::size_t linkedCompetingHeads = 0;
    bool equalScore = false;
    std::string outcome;
};

struct RestorePreferencePreview {
    std::string subject;
    PersonalState localState = PersonalState::Unobserved;
    std::optional<Preference> localValue;
    PersonalState sourceState = PersonalState::Unobserved;
    std::optional<Preference> sourceValue;
    PersonalState linkedState = PersonalState::Unobserved;
    std::optional<Preference> linkedValue;
    bool linkedConflict = false;
    std::size_t linkedCompetingHeads = 0;
    std::string outcome;
};

struct RestoreForeignAnnotationPreview {
    std::string listener, subject, kind;
    PersonalState state = PersonalState::Unobserved;
    std::optional<unsigned> score;
    std::optional<Preference> preference;
    std::string origin;
};

enum class RestoreGenreCuration { Uncaptured, KeepPrior, UseCheckpoint, ReplacePrior };

struct CheckpointRestorePreview {
    RestoreGenreCuration genreCuration = RestoreGenreCuration::Uncaptured;
    std::string priorGeneration;
    std::string localListener;
    std::optional<std::string> sourceListener;
    bool sourceListenerKnown = false;
    std::optional<std::string> selectedSourceListener;
    bool alreadyLinked = false;
    bool requiresReconciliationChoice = false;
    bool linkEligible = false;
    CheckpointLineage source;
    musicdata::BundleRecoveryPoint point;
    CheckpointPointKind pointKind = CheckpointPointKind::Current;
    std::vector<musicdata::BundleRecoveryPoint> unrecoveredSuffix;
    std::vector<RestoreListenerSummary> localListeners;
    std::vector<RestoreListenerSummary> sourceListeners;
    std::vector<RestoreRatingPreview> ratings;
    std::vector<RestorePreferencePreview> preferences;
    std::vector<RestoreForeignAnnotationPreview> foreignAnnotations;
    std::uint64_t priorListens = 0;
    std::uint64_t sourceListens = 0;
    std::uint64_t mergedListens = 0;
    std::string legacyAdoption;
};

struct ActivateCheckpointRestore {
    std::filesystem::path source, destination;
    CheckpointLineage lineage;
    musicdata::BundleRecoveryPoint point;
    std::string priorGeneration;
    std::string operation;
    std::string listener;
    ListenerReconciliation reconciliation = ListenerReconciliation::None;
    bool acceptPrefix = false;
    std::string legacyAdoption = {};
    std::optional<AppPaths::Profile> targetProfile = std::nullopt;
};

struct CheckpointActivationOutcome {
    std::string operation;
    std::string priorGeneration;
    std::string localListener;
    std::optional<std::string> reconciledListener;
    ListenerReconciliation reconciliation = ListenerReconciliation::None;
    CheckpointLineage source, installed;
    musicdata::BundleRecoveryPoint point;
    bool replayed = false;
};

enum class ActivationPhase {
    BeforeReclaimDelete,
    AfterReclaimQuarantine,
    AfterReclaimOwnerMarked,
    BeforeVerifyNewStage,
    BeforeStagedCutRecord,
    BeforeReceiptPublish,
    AfterReceiptPublish,
    AfterStagePromote,
    BeforeStageCleanup,
};
using ActivationProgress = std::function<void(ActivationPhase)>;

enum class FreshRestorePhase {
    BeforePublish,
    AfterPublishBeforeOwnerClear,
    AfterReclaimQuarantine,
    AfterReclaimOwnerMarked,
    AfterReclaimFirstUnlink,
};
using FreshRestoreProgress = std::function<void(FreshRestorePhase)>;

CoreResult<CheckpointRestoreOutcome> restoreCheckpoint(const RestoreCheckpoint &command,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {},
    FreshRestoreProgress progress = {});

// Creates an empty Core and History pair in a profile that has no library, and
// selects it. The steps and their recovery are those of an activated restore.
// Returns the generation, or the selected one when there already is one. The
// caller owns the profile exclusively and has checked everything outside the
// generations directory. Refuses when that directory holds anything other than
// what an earlier interrupted call left, which is removed first.
CoreResult<GenerationId> createNewInstallation(const AppPaths::Profile &profile, ActivationProgress progress = {});

// Whether this entry of the generations directory is the new installation that
// the staging record names, stopped before its selection was published. False
// without a sound record.
bool isUnpublishedInstallation(const AppPaths::Profile &profile, std::string_view entry);

CoreResult<CheckpointRestorePreview> previewCheckpointRestore(const PreviewCheckpointRestore &command,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});

CoreResult<CheckpointActivationOutcome> activateCheckpointRestore(const ActivateCheckpointRestore &command,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {},
    ActivationProgress progress = {});

}
