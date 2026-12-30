#pragma once

#include "reco/TrackScorer.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct RadioProfile {
    enum class Origin { Manual, Learned, Unknown };

    std::string name;
    std::string createdAtUtc;
    std::string modifiedAtUtc;
    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    TrackScorer::RadioSessionDecay sessionDecay = TrackScorer::defaultSessionDecay();
    Origin origin = Origin::Unknown;
};

bool operator==(const RadioProfile &left, const RadioProfile &right);
bool operator!=(const RadioProfile &left, const RadioProfile &right);

class RadioProfileStore final {
public:
    static constexpr int HistoryLimit = 50;

    struct History {
        std::vector<RadioProfile> snapshots;
        int current = 0;
    };
    RadioProfileStore();

    // When no profile file exists yet, a valid legacy scoring-weight JSON value
    // seeds Default before the store is persisted. Callers obtain that value
    // from the library database; subsequent loads ignore it.
    // Returns false and holds factory defaults when the file cannot be used. The
    // next save() first keeps that file as radio-profiles.json.damaged.
    bool load(std::string_view legacyWeightsJson = {}, bool persistLegacy = true);
    bool save() const;

    const std::vector<RadioProfile> &profiles() const;
    std::string activeProfileName() const;
    const RadioProfile &activeProfile() const;
    bool setProfiles(std::vector<RadioProfile> profiles, const std::string &activeProfileName);
    bool setActiveProfileName(const std::string &name);
    bool saveProfile(const std::string &name, const RadioProfile &profile);
    bool deleteProfile(const std::string &name);
    bool importProfile(const RadioProfile &profile, bool replace, bool dryRun, std::string *error);

    // Preview changes replace the live profile without creating a persistence
    // boundary. commitActivePreview() adds one immutable undo snapshot once a
    // dialog's debounce timer expires.
    bool previewActiveProfile(const RadioProfile &profile);
    bool commitActivePreview();
    bool restoreActiveProfile(const RadioProfile &profile);
    bool canUndo() const;
    bool canRedo() const;
    bool undo();
    bool redo();
    bool createProfile(const std::string &name, bool duplicateActive);
    bool renameActiveProfile(const std::string &name);
    bool deleteActiveProfile();
    bool resetActiveProfile();

    static RadioProfile defaultProfile();
    static std::string storagePath();

private:
    RadioProfile *activeProfileMutable();
    const History *activeHistory() const;
    History *activeHistoryMutable();
    void ensureHistory(const std::string &name, const RadioProfile &profile);
    void pushActiveSnapshot();
    void restoreFactoryDefaults();
    bool rejectStorage();
    bool keepRejectedStorage() const;

    std::vector<RadioProfile> m_profiles;
    std::string m_activeProfileName;
    // Set while storagePath() holds a file this store could not use.
    mutable bool m_storageRejected = false;
    std::unordered_map<std::string, History> m_histories;
};
