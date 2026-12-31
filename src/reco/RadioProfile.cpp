#include "reco/RadioProfile.h"

#include "app/AppPaths.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "reco/RadioProfileExchange.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace {

using muzaiten::native::Json;

std::string nowUtc()
{
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    const std::time_t secs = static_cast<std::time_t>(ms.count() / 1000);
    int millis = static_cast<int>(ms.count() % 1000);
    if (millis < 0) millis += 1000;
    std::tm utc{};
    ::gmtime_r(&secs, &utc);
    char buf[32]{};
    const int n = std::snprintf(
        buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
        utc.tm_hour, utc.tm_min, utc.tm_sec, millis);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

Json decayToJson(const TrackScorer::RadioSessionDecay &decay)
{
    return Json{
        {"decayStartTrack", decay.decayStartTrack},
        {"decayCurve", decay.decayCurve},
        {"noveltyDecayFloor", decay.noveltyDecayFloor},
        {"ratingDecayFloor", decay.ratingDecayFloor},
    };
}

// The limits RadioProfileExchange::parse applies to an imported profile. A
// missing or unusable value keeps its default, so one damaged entry neither
// reaches scoring nor discards the other profiles.
TrackScorer::RadioSessionDecay decayFromJson(const Json &object)
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    const auto within = [&object](std::string_view key, double minimum, double maximum) -> std::optional<double> {
        const Json *field = muzaiten::native::findField(object, key);
        const auto number = field != nullptr ? muzaiten::native::getDouble(*field) : std::nullopt;
        return number && std::isfinite(*number) && *number >= minimum && *number <= maximum ? number : std::nullopt;
    };
    if (const auto start = within("decayStartTrack", 1.0, 1000.0); start && std::floor(*start) == *start) {
        decay.decayStartTrack = static_cast<int>(*start);
    }
    decay.decayCurve = within("decayCurve", 0.0, 1.0).value_or(decay.decayCurve);
    decay.noveltyDecayFloor = within("noveltyDecayFloor", 0.0, 1.0).value_or(decay.noveltyDecayFloor);
    decay.ratingDecayFloor = within("ratingDecayFloor", 0.0, 1.0).value_or(decay.ratingDecayFloor);
    return decay;
}

Json profileToJson(const RadioProfile &profile)
{
    const std::string weightsBytes = TrackScorer::weightsToJson(profile.weights);
    auto weights = muzaiten::native::parseJson(weightsBytes);
    return Json{
        {"name", profile.name},
        {"createdAtUtc", profile.createdAtUtc},
        {"modifiedAtUtc", profile.modifiedAtUtc},
        {"weights", (weights && weights->is_object()) ? std::move(*weights) : Json::object()},
        {"sessionDecay", decayToJson(profile.sessionDecay)},
        {"origin", RadioProfileExchange::originName(profile.origin)},
    };
}

Json historyToJson(const RadioProfileStore::History &history)
{
    Json snapshots = Json::array();
    for (const RadioProfile &snapshot : history.snapshots) {
        snapshots.push_back(profileToJson(snapshot));
    }
    return Json{{"current", history.current}, {"snapshots", std::move(snapshots)}};
}

bool profileFromJson(const Json &value, RadioProfile *profile, std::string *error)
{
    if (!value.is_object()) {
        *error = "profile is not an object";
        return false;
    }
    RadioProfile parsed;
    parsed.name = muzaiten::native::trimUnicode(muzaiten::native::getString(value, "name"));
    if (parsed.name.empty()) {
        *error = "profile name is empty";
        return false;
    }
    const std::string origin = muzaiten::native::getString(value, "origin");
    if (origin == "manual") {
        parsed.origin = RadioProfile::Origin::Manual;
    } else if (origin == "learned"
               || (origin.empty() && parsed.name.starts_with("learned-"))) {
        parsed.origin = RadioProfile::Origin::Learned;
    }
    parsed.createdAtUtc = muzaiten::native::getString(value, "createdAtUtc");
    parsed.modifiedAtUtc = muzaiten::native::getString(value, "modifiedAtUtc");
    if (parsed.createdAtUtc.empty()) {
        parsed.createdAtUtc = nowUtc();
    }
    if (parsed.modifiedAtUtc.empty()) {
        parsed.modifiedAtUtc = parsed.createdAtUtc;
    }
    const Json *weights = muzaiten::native::getObject(value, "weights");
    if (weights == nullptr) {
        *error = "profile weights are not an object";
        return false;
    }
    std::string weightsError;
    const std::string dumpedWeights = muzaiten::native::dumpJson(*weights);
    parsed.weights = TrackScorer::weightsFromJson(dumpedWeights, &weightsError);
    if (!weightsError.empty()) {
        *error = "invalid profile weights: " + weightsError;
        return false;
    }
    const Json *decay = muzaiten::native::getObject(value, "sessionDecay");
    if (decay == nullptr) {
        *error = "profile session decay is not an object";
        return false;
    }
    parsed.sessionDecay = decayFromJson(*decay);
    *profile = std::move(parsed);
    return true;
}

} // namespace

bool operator==(const RadioProfile &left, const RadioProfile &right)
{
    return left.name == right.name
        && left.origin == right.origin
        && left.createdAtUtc == right.createdAtUtc
        && left.modifiedAtUtc == right.modifiedAtUtc
        && TrackScorer::weightsToJson(left.weights) == TrackScorer::weightsToJson(right.weights)
        && left.sessionDecay.decayStartTrack == right.sessionDecay.decayStartTrack
        && left.sessionDecay.decayCurve == right.sessionDecay.decayCurve
        && left.sessionDecay.noveltyDecayFloor == right.sessionDecay.noveltyDecayFloor
        && left.sessionDecay.ratingDecayFloor == right.sessionDecay.ratingDecayFloor;
}

bool operator!=(const RadioProfile &left, const RadioProfile &right)
{
    return !(left == right);
}

RadioProfileStore::RadioProfileStore()
{
    restoreFactoryDefaults();
}

bool RadioProfileStore::load(std::string_view legacyWeightsJson, bool persistLegacy)
{
    const std::string path = storagePath();
    const std::filesystem::path fsPath(path);
    std::error_code ec;
    m_storageRejected = false;
    if (!std::filesystem::exists(fsPath, ec)) {
        restoreFactoryDefaults();
        if (!legacyWeightsJson.empty()) {
            std::string error;
            const TrackScorer::Weights legacyWeights = TrackScorer::weightsFromJson(legacyWeightsJson, &error);
            if (error.empty()) {
                RadioProfile profile = activeProfile();
                profile.weights = legacyWeights;
                profile.origin = RadioProfile::Origin::Unknown;
                previewActiveProfile(profile);
                commitActivePreview();
                if (persistLegacy) {
                    save();
                }
            }
        }
        return true;
    }
    const auto text = muzaiten::native::readFileText(fsPath);
    if (!text) {
        muzaiten::native::logWarnf("Could not read radio profiles: %s", path.c_str());
        return rejectStorage();
    }
    const auto document = muzaiten::native::parseJson(*text);
    if (!document || !document->is_object()) {
        muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s", path.c_str());
        return rejectStorage();
    }
    const Json *profiles = muzaiten::native::getArray(*document, "profiles");
    std::vector<RadioProfile> loaded;
    if (profiles != nullptr) {
        loaded.reserve(profiles->size());
    }
    std::unordered_set<std::string> names;
    if (profiles != nullptr) {
        for (const Json &value : *profiles) {
            RadioProfile profile;
            std::string error;
            if (!profileFromJson(value, &profile, &error) || names.contains(profile.name)) {
                muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s %s", path.c_str(), error.c_str());
                return rejectStorage();
            }
            names.insert(profile.name);
            loaded.push_back(std::move(profile));
        }
    }
    const std::string active = muzaiten::native::getString(*document, "activeProfile");
    if (loaded.empty() || !names.contains(active)) {
        muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s", path.c_str());
        return rejectStorage();
    }
    std::unordered_map<std::string, History> histories;
    const Json *historiesObject = muzaiten::native::getObject(*document, "histories");
    for (const RadioProfile &profile : loaded) {
        History history;
        const Json *historyObject = historiesObject != nullptr
            ? muzaiten::native::getObject(*historiesObject, profile.name)
            : nullptr;
        if (historyObject != nullptr) {
            if (const Json *snapshots = muzaiten::native::getArray(*historyObject, "snapshots")) {
                for (const Json &snapshotValue : *snapshots) {
                    RadioProfile snapshot;
                    std::string error;
                    if (!profileFromJson(snapshotValue, &snapshot, &error)) {
                        muzaiten::native::logWarnf("Ignoring malformed radio profile history: %s %s", path.c_str(), error.c_str());
                        return rejectStorage();
                    }
                    history.snapshots.push_back(std::move(snapshot));
                }
            }
        }
        if (history.snapshots.empty()) {
            history.snapshots.push_back(profile);
        }
        if (static_cast<int>(history.snapshots.size()) > HistoryLimit) {
            history.snapshots.erase(
                history.snapshots.begin(),
                history.snapshots.begin() + (static_cast<std::ptrdiff_t>(history.snapshots.size()) - HistoryLimit));
        }
        const int lastSnapshot = static_cast<int>(history.snapshots.size()) - 1;
        int current = lastSnapshot;
        if (historyObject != nullptr) {
            if (const Json *curField = muzaiten::native::findField(*historyObject, "current")) {
                if (const auto parsed = muzaiten::native::getDouble(*curField)) {
                    current = static_cast<int>(*parsed);
                }
            }
        }
        history.current = std::clamp(current, 0, lastSnapshot);
        // The persisted profile is authoritative for compatibility with files
        // written before histories existed; align its current snapshot with it.
        history.snapshots[static_cast<std::size_t>(history.current)] = profile;
        histories.emplace(profile.name, std::move(history));
    }
    m_profiles = std::move(loaded);
    m_activeProfileName = active;
    m_histories = std::move(histories);
    return true;
}

// Edits made on top of factory defaults must not erase what the file still holds.
bool RadioProfileStore::rejectStorage()
{
    restoreFactoryDefaults();
    m_storageRejected = true;
    return false;
}

bool RadioProfileStore::keepRejectedStorage() const
{
    const std::string path = storagePath();
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::string kept = path + ".damaged" + (attempt == 0 ? std::string{} : "." + std::to_string(attempt));
        std::error_code ec;
        if (std::filesystem::copy_file(path, kept, std::filesystem::copy_options::none, ec)) {
            muzaiten::native::logWarnf("Kept unusable radio profiles as %s", kept.c_str());
            m_storageRejected = false;
            return true;
        }
        if (ec != std::errc::file_exists) {
            break;
        }
    }
    return false;
}

bool RadioProfileStore::save() const
{
    Json profiles = Json::array();
    for (const RadioProfile &profile : m_profiles) {
        profiles.push_back(profileToJson(profile));
    }
    Json histories = Json::object();
    for (const auto &[name, history] : m_histories) {
        histories[name] = historyToJson(history);
    }
    const Json root{
        {"version", 1},
        {"activeProfile", m_activeProfileName},
        {"profiles", std::move(profiles)},
        {"histories", std::move(histories)},
    };
    const std::string path = storagePath();
    if (m_storageRejected && !keepRejectedStorage()) {
        muzaiten::native::logWarnf("Could not save radio profiles over an unusable file: %s", path.c_str());
        return false;
    }
    const std::string bytes = muzaiten::native::dumpJson(root, 4) + "\n";
    const auto written = muzaiten::native::atomicWriteFile(std::filesystem::path(path), bytes);
    if (!written) {
        muzaiten::native::logWarnf("Could not save radio profiles: %s", path.c_str());
        return false;
    }
    return true;
}

const std::vector<RadioProfile> &RadioProfileStore::profiles() const
{
    return m_profiles;
}

std::string RadioProfileStore::activeProfileName() const
{
    return m_activeProfileName;
}

const RadioProfile &RadioProfileStore::activeProfile() const
{
    for (const RadioProfile &profile : m_profiles) {
        if (profile.name == m_activeProfileName) {
            return profile;
        }
    }
    return m_profiles.front();
}

bool RadioProfileStore::setProfiles(std::vector<RadioProfile> profiles, const std::string &activeProfileName)
{
    if (profiles.empty()) {
        return false;
    }
    std::unordered_set<std::string> names;
    for (const RadioProfile &profile : profiles) {
        if (muzaiten::native::trimUnicode(profile.name).empty() || names.contains(profile.name)) {
            return false;
        }
        names.insert(profile.name);
    }
    if (!names.contains(activeProfileName)) {
        return false;
    }
    m_profiles = std::move(profiles);
    m_activeProfileName = activeProfileName;
    m_histories.clear();
    for (const RadioProfile &profile : m_profiles) {
        ensureHistory(profile.name, profile);
    }
    return true;
}

RadioProfile *RadioProfileStore::activeProfileMutable()
{
    for (RadioProfile &profile : m_profiles) {
        if (profile.name == m_activeProfileName) {
            return &profile;
        }
    }
    return nullptr;
}

const RadioProfileStore::History *RadioProfileStore::activeHistory() const
{
    const auto it = m_histories.find(m_activeProfileName);
    return it == m_histories.end() ? nullptr : &it->second;
}

RadioProfileStore::History *RadioProfileStore::activeHistoryMutable()
{
    const auto it = m_histories.find(m_activeProfileName);
    return it == m_histories.end() ? nullptr : &it->second;
}

void RadioProfileStore::ensureHistory(const std::string &name, const RadioProfile &profile)
{
    if (!m_histories.contains(name)) {
        m_histories.emplace(name, History{{profile}, 0});
    }
}

void RadioProfileStore::pushActiveSnapshot()
{
    RadioProfile *profile = activeProfileMutable();
    History *history = activeHistoryMutable();
    if (profile == nullptr || history == nullptr) {
        return;
    }
    if (history->current >= 0
        && static_cast<std::size_t>(history->current + 1) < history->snapshots.size()) {
        history->snapshots.resize(static_cast<std::size_t>(history->current + 1));
    }
    if (history->current >= 0
        && static_cast<std::size_t>(history->current) < history->snapshots.size()
        && history->snapshots[static_cast<std::size_t>(history->current)] == *profile) {
        return;
    }
    history->snapshots.push_back(*profile);
    if (static_cast<int>(history->snapshots.size()) > HistoryLimit) {
        history->snapshots.erase(
            history->snapshots.begin(),
            history->snapshots.begin() + (static_cast<std::ptrdiff_t>(history->snapshots.size()) - HistoryLimit));
    }
    history->current = static_cast<int>(history->snapshots.size()) - 1;
}

bool RadioProfileStore::previewActiveProfile(const RadioProfile &profile)
{
    RadioProfile *current = activeProfileMutable();
    if (current == nullptr || profile.name != m_activeProfileName
        || muzaiten::native::trimUnicode(profile.name).empty()) {
        return false;
    }
    *current = profile;
    current->modifiedAtUtc = nowUtc();
    return true;
}

bool RadioProfileStore::commitActivePreview()
{
    if (activeProfileMutable() == nullptr) {
        return false;
    }
    pushActiveSnapshot();
    return true;
}

bool RadioProfileStore::restoreActiveProfile(const RadioProfile &profile)
{
    RadioProfile *current = activeProfileMutable();
    if (current == nullptr || profile.name != m_activeProfileName) {
        return false;
    }
    *current = profile;
    return true;
}

bool RadioProfileStore::canUndo() const
{
    const History *history = activeHistory();
    return history != nullptr && history->current > 0;
}

bool RadioProfileStore::canRedo() const
{
    const History *history = activeHistory();
    return history != nullptr && history->current + 1 < static_cast<int>(history->snapshots.size());
}

bool RadioProfileStore::undo()
{
    History *history = activeHistoryMutable();
    RadioProfile *profile = activeProfileMutable();
    if (history == nullptr || profile == nullptr || history->current <= 0) {
        return false;
    }
    --history->current;
    *profile = history->snapshots[static_cast<std::size_t>(history->current)];
    return true;
}

bool RadioProfileStore::redo()
{
    History *history = activeHistoryMutable();
    RadioProfile *profile = activeProfileMutable();
    if (history == nullptr || profile == nullptr
        || history->current + 1 >= static_cast<int>(history->snapshots.size())) {
        return false;
    }
    ++history->current;
    *profile = history->snapshots[static_cast<std::size_t>(history->current)];
    return true;
}

bool RadioProfileStore::createProfile(const std::string &name, bool duplicateActive)
{
    const std::string trimmed = muzaiten::native::trimUnicode(name);
    if (trimmed.empty() || m_histories.contains(trimmed)) {
        return false;
    }
    RadioProfile profile = duplicateActive ? activeProfile() : defaultProfile();
    profile.name = trimmed;
    profile.createdAtUtc = nowUtc();
    profile.modifiedAtUtc = profile.createdAtUtc;
    m_profiles.push_back(profile);
    m_activeProfileName = trimmed;
    ensureHistory(trimmed, profile);
    return true;
}

bool RadioProfileStore::renameActiveProfile(const std::string &name)
{
    const std::string trimmed = muzaiten::native::trimUnicode(name);
    RadioProfile *profile = activeProfileMutable();
    if (profile == nullptr || trimmed.empty() || (trimmed != profile->name && m_histories.contains(trimmed))) {
        return false;
    }
    const std::string oldName = profile->name;
    profile->name = trimmed;
    profile->modifiedAtUtc = nowUtc();
    History history;
    if (const auto it = m_histories.find(oldName); it != m_histories.end()) {
        history = std::move(it->second);
        m_histories.erase(it);
    }
    for (RadioProfile &snapshot : history.snapshots) {
        snapshot.name = trimmed;
    }
    m_histories.emplace(trimmed, std::move(history));
    m_activeProfileName = trimmed;
    commitActivePreview();
    return true;
}

bool RadioProfileStore::deleteActiveProfile()
{
    if (m_activeProfileName == "Default" || m_profiles.size() <= 1) {
        return false;
    }
    const std::string deleted = m_activeProfileName;
    m_profiles.erase(std::remove_if(m_profiles.begin(), m_profiles.end(), [&deleted](const RadioProfile &profile) {
        return profile.name == deleted;
    }), m_profiles.end());
    m_histories.erase(deleted);
    m_activeProfileName = m_profiles.front().name;
    return true;
}

bool RadioProfileStore::resetActiveProfile()
{
    RadioProfile *profile = activeProfileMutable();
    if (profile == nullptr) {
        return false;
    }
    profile->weights = TrackScorer::defaultWeights();
    profile->sessionDecay = TrackScorer::defaultSessionDecay();
    profile->origin = RadioProfile::Origin::Manual;
    profile->modifiedAtUtc = nowUtc();
    pushActiveSnapshot();
    return true;
}

bool RadioProfileStore::setActiveProfileName(const std::string &name)
{
    for (const RadioProfile &profile : m_profiles) {
        if (profile.name == name) {
            m_activeProfileName = name;
            return true;
        }
    }
    return false;
}

bool RadioProfileStore::saveProfile(const std::string &name, const RadioProfile &profile)
{
    const std::string trimmed = muzaiten::native::trimUnicode(name);
    if (trimmed.empty()) {
        return false;
    }

    RadioProfile saved = profile;
    saved.name = trimmed;
    saved.modifiedAtUtc = nowUtc();
    for (RadioProfile &existing : m_profiles) {
        if (existing.name != trimmed) {
            continue;
        }
        saved.createdAtUtc = existing.createdAtUtc;
        existing = saved;
        m_histories[trimmed] = History{{saved}, 0};
        return true;
    }

    saved.createdAtUtc = saved.modifiedAtUtc;
    m_profiles.push_back(saved);
    ensureHistory(trimmed, saved);
    return true;
}

bool RadioProfileStore::deleteProfile(const std::string &name)
{
    if (name == "Default" || m_profiles.size() <= 1) {
        return false;
    }
    const auto it = std::find_if(m_profiles.cbegin(), m_profiles.cend(), [&name](const RadioProfile &profile) {
        return profile.name == name;
    });
    if (it == m_profiles.cend()) {
        return false;
    }
    const bool deletingActive = name == m_activeProfileName;
    m_profiles.erase(m_profiles.begin() + (it - m_profiles.cbegin()));
    m_histories.erase(name);
    if (deletingActive) {
        m_activeProfileName = m_profiles.front().name;
    }
    return true;
}

RadioProfile RadioProfileStore::defaultProfile()
{
    const std::string timestamp = nowUtc();
    return {"Default", timestamp, timestamp,
            TrackScorer::defaultWeights(), TrackScorer::defaultSessionDecay(), RadioProfile::Origin::Manual};
}

bool RadioProfileStore::importProfile(const RadioProfile &profile, bool replace, bool dryRun, std::string *error)
{
    std::string bytes;
    if (profile.origin == RadioProfile::Origin::Unknown) {
        *error = "Imported profile must have a manual or learned origin.";
        return false;
    }
    if (!RadioProfileExchange::encode(profile, true, &bytes, error)) {
        return false;
    }
    const bool exists = std::any_of(m_profiles.cbegin(), m_profiles.cend(), [&profile](const RadioProfile &entry) {
        return entry.name == profile.name;
    });
    if (dryRun) {
        return true;
    }
    if (exists && !replace) {
        *error = "Profile already exists: " + profile.name + ". Explicit replace is required.";
        return false;
    }
    RadioProfileStore candidate = *this;
    if (!candidate.saveProfile(profile.name, profile) || !candidate.save()) {
        *error = "Could not save imported radio profile.";
        return false;
    }
    *this = std::move(candidate);
    return true;
}

std::string RadioProfileStore::storagePath()
{
    const std::filesystem::path p = std::filesystem::path(AppPaths::configDir()) / "radio-profiles.json";
    return p.string();
}

void RadioProfileStore::restoreFactoryDefaults()
{
    m_profiles = {defaultProfile()};
    m_activeProfileName = m_profiles.front().name;
    m_histories.clear();
    ensureHistory(m_activeProfileName, m_profiles.front());
}
