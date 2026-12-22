#include "reco/RadioProfile.h"

#include "app/AppPaths.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "reco/RadioProfileExchange.h"

#include <QSet>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

namespace {

using muzaiten::native::Json;

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

QString nowUtc()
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
    return n > 0 ? QString::fromLatin1(buf, n) : QString{};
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

TrackScorer::RadioSessionDecay decayFromJson(const Json &object)
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    if (const Json *v = muzaiten::native::findField(object, "decayStartTrack")) {
        if (const auto n = muzaiten::native::getDouble(*v)) {
            decay.decayStartTrack = static_cast<int>(*n);
        }
    }
    if (const Json *v = muzaiten::native::findField(object, "decayCurve")) {
        if (const auto n = muzaiten::native::getDouble(*v)) {
            decay.decayCurve = *n;
        }
    }
    if (const Json *v = muzaiten::native::findField(object, "noveltyDecayFloor")) {
        if (const auto n = muzaiten::native::getDouble(*v)) {
            decay.noveltyDecayFloor = *n;
        }
    }
    if (const Json *v = muzaiten::native::findField(object, "ratingDecayFloor")) {
        if (const auto n = muzaiten::native::getDouble(*v)) {
            decay.ratingDecayFloor = *n;
        }
    }
    return decay;
}

Json profileToJson(const RadioProfile &profile)
{
    const QByteArray weightsBytes = TrackScorer::weightsToJson(profile.weights);
    auto weights = muzaiten::native::parseJson(
        std::string_view(weightsBytes.constData(), static_cast<std::size_t>(weightsBytes.size())));
    return Json{
        {"name", toStdString(profile.name)},
        {"createdAtUtc", toStdString(profile.createdAtUtc)},
        {"modifiedAtUtc", toStdString(profile.modifiedAtUtc)},
        {"weights", (weights && weights->is_object()) ? std::move(*weights) : Json::object()},
        {"sessionDecay", decayToJson(profile.sessionDecay)},
        {"origin", toStdString(RadioProfileExchange::originName(profile.origin))},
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

bool profileFromJson(const Json &value, RadioProfile *profile, QString *error)
{
    if (!value.is_object()) {
        *error = QStringLiteral("profile is not an object");
        return false;
    }
    RadioProfile parsed;
    parsed.name = toQString(muzaiten::native::getString(value, "name")).trimmed();
    if (parsed.name.isEmpty()) {
        *error = QStringLiteral("profile name is empty");
        return false;
    }
    const std::string origin = muzaiten::native::getString(value, "origin");
    if (origin == "manual") {
        parsed.origin = RadioProfile::Origin::Manual;
    } else if (origin == "learned"
               || (origin.empty() && parsed.name.startsWith(QLatin1String("learned-")))) {
        parsed.origin = RadioProfile::Origin::Learned;
    }
    parsed.createdAtUtc = toQString(muzaiten::native::getString(value, "createdAtUtc"));
    parsed.modifiedAtUtc = toQString(muzaiten::native::getString(value, "modifiedAtUtc"));
    if (parsed.createdAtUtc.isEmpty()) {
        parsed.createdAtUtc = nowUtc();
    }
    if (parsed.modifiedAtUtc.isEmpty()) {
        parsed.modifiedAtUtc = parsed.createdAtUtc;
    }
    const Json *weights = muzaiten::native::getObject(value, "weights");
    if (weights == nullptr) {
        *error = QStringLiteral("profile weights are not an object");
        return false;
    }
    QString weightsError;
    const std::string dumpedWeights = muzaiten::native::dumpJson(*weights);
    parsed.weights = TrackScorer::weightsFromJson(
        QByteArray(dumpedWeights.data(), static_cast<qsizetype>(dumpedWeights.size())),
        &weightsError);
    if (!weightsError.isEmpty()) {
        *error = QStringLiteral("invalid profile weights: %1").arg(weightsError);
        return false;
    }
    const Json *decay = muzaiten::native::getObject(value, "sessionDecay");
    if (decay == nullptr) {
        *error = QStringLiteral("profile session decay is not an object");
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

bool RadioProfileStore::load(const QByteArray &legacyWeightsJson, bool persistLegacy)
{
    const QString path = storagePath();
    const std::filesystem::path fsPath(toStdString(path));
    std::error_code ec;
    if (!std::filesystem::exists(fsPath, ec)) {
        restoreFactoryDefaults();
        if (!legacyWeightsJson.isEmpty()) {
            QString error;
            const TrackScorer::Weights legacyWeights = TrackScorer::weightsFromJson(legacyWeightsJson, &error);
            if (error.isEmpty()) {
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
        muzaiten::native::logWarnf("Could not read radio profiles: %s", qPrintable(path));
        restoreFactoryDefaults();
        return false;
    }
    const auto document = muzaiten::native::parseJson(*text);
    if (!document || !document->is_object()) {
        muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s", qPrintable(path));
        restoreFactoryDefaults();
        return false;
    }
    const Json *profiles = muzaiten::native::getArray(*document, "profiles");
    QVector<RadioProfile> loaded;
    if (profiles != nullptr) {
        loaded.reserve(static_cast<qsizetype>(profiles->size()));
    }
    QSet<QString> names;
    if (profiles != nullptr) {
        for (const Json &value : *profiles) {
            RadioProfile profile;
            QString error;
            if (!profileFromJson(value, &profile, &error) || names.contains(profile.name)) {
                muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s %s", qPrintable(path), qPrintable(error));
                restoreFactoryDefaults();
                return false;
            }
            names.insert(profile.name);
            loaded.push_back(std::move(profile));
        }
    }
    const QString active = toQString(muzaiten::native::getString(*document, "activeProfile"));
    if (loaded.isEmpty() || !names.contains(active)) {
        muzaiten::native::logWarnf("Ignoring malformed radio profiles: %s", qPrintable(path));
        restoreFactoryDefaults();
        return false;
    }
    QHash<QString, History> histories;
    const Json *historiesObject = muzaiten::native::getObject(*document, "histories");
    for (const RadioProfile &profile : loaded) {
        History history;
        const Json *historyObject = historiesObject != nullptr
            ? muzaiten::native::getObject(*historiesObject, toStdString(profile.name))
            : nullptr;
        if (historyObject != nullptr) {
            if (const Json *snapshots = muzaiten::native::getArray(*historyObject, "snapshots")) {
                for (const Json &snapshotValue : *snapshots) {
                    RadioProfile snapshot;
                    QString error;
                    if (!profileFromJson(snapshotValue, &snapshot, &error)) {
                        muzaiten::native::logWarnf("Ignoring malformed radio profile history: %s %s", qPrintable(path), qPrintable(error));
                        restoreFactoryDefaults();
                        return false;
                    }
                    history.snapshots.push_back(std::move(snapshot));
                }
            }
        }
        if (history.snapshots.isEmpty()) {
            history.snapshots.push_back(profile);
        }
        while (history.snapshots.size() > HistoryLimit) {
            history.snapshots.removeFirst();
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
        history.snapshots[history.current] = profile;
        histories.insert(profile.name, std::move(history));
    }
    m_profiles = std::move(loaded);
    m_activeProfileName = active;
    m_histories = std::move(histories);
    return true;
}

bool RadioProfileStore::save() const
{
    Json profiles = Json::array();
    for (const RadioProfile &profile : m_profiles) {
        profiles.push_back(profileToJson(profile));
    }
    Json histories = Json::object();
    for (auto it = m_histories.cbegin(); it != m_histories.cend(); ++it) {
        histories[toStdString(it.key())] = historyToJson(it.value());
    }
    const Json root{
        {"version", 1},
        {"activeProfile", toStdString(m_activeProfileName)},
        {"profiles", std::move(profiles)},
        {"histories", std::move(histories)},
    };
    const QString path = storagePath();
    const std::string bytes = muzaiten::native::dumpJson(root, 4) + "\n";
    const auto written = muzaiten::native::atomicWriteFile(std::filesystem::path(toStdString(path)), bytes);
    if (!written) {
        muzaiten::native::logWarnf("Could not save radio profiles: %s", qPrintable(path));
        return false;
    }
    return true;
}

const QVector<RadioProfile> &RadioProfileStore::profiles() const
{
    return m_profiles;
}

QString RadioProfileStore::activeProfileName() const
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

bool RadioProfileStore::setProfiles(QVector<RadioProfile> profiles, const QString &activeProfileName)
{
    if (profiles.isEmpty()) {
        return false;
    }
    QSet<QString> names;
    for (const RadioProfile &profile : profiles) {
        if (profile.name.trimmed().isEmpty() || names.contains(profile.name)) {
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
    const auto it = m_histories.constFind(m_activeProfileName);
    return it == m_histories.cend() ? nullptr : &it.value();
}

RadioProfileStore::History *RadioProfileStore::activeHistoryMutable()
{
    const auto it = m_histories.find(m_activeProfileName);
    return it == m_histories.end() ? nullptr : &it.value();
}

void RadioProfileStore::ensureHistory(const QString &name, const RadioProfile &profile)
{
    if (!m_histories.contains(name)) {
        m_histories.insert(name, History{{profile}, 0});
    }
}

void RadioProfileStore::pushActiveSnapshot()
{
    RadioProfile *profile = activeProfileMutable();
    History *history = activeHistoryMutable();
    if (profile == nullptr || history == nullptr) {
        return;
    }
    while (history->snapshots.size() > history->current + 1) {
        history->snapshots.removeLast();
    }
    if (history->snapshots.value(history->current) == *profile) {
        return;
    }
    history->snapshots.push_back(*profile);
    while (history->snapshots.size() > HistoryLimit) {
        history->snapshots.removeFirst();
    }
    history->current = static_cast<int>(history->snapshots.size()) - 1;
}

bool RadioProfileStore::previewActiveProfile(const RadioProfile &profile)
{
    RadioProfile *current = activeProfileMutable();
    if (current == nullptr || profile.name != m_activeProfileName || profile.name.trimmed().isEmpty()) {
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
    return history != nullptr && history->current + 1 < history->snapshots.size();
}

bool RadioProfileStore::undo()
{
    History *history = activeHistoryMutable();
    RadioProfile *profile = activeProfileMutable();
    if (history == nullptr || profile == nullptr || history->current <= 0) {
        return false;
    }
    --history->current;
    *profile = history->snapshots.at(history->current);
    return true;
}

bool RadioProfileStore::redo()
{
    History *history = activeHistoryMutable();
    RadioProfile *profile = activeProfileMutable();
    if (history == nullptr || profile == nullptr || history->current + 1 >= history->snapshots.size()) {
        return false;
    }
    ++history->current;
    *profile = history->snapshots.at(history->current);
    return true;
}

bool RadioProfileStore::createProfile(const QString &name, bool duplicateActive)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty() || m_histories.contains(trimmed)) {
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

bool RadioProfileStore::renameActiveProfile(const QString &name)
{
    const QString trimmed = name.trimmed();
    RadioProfile *profile = activeProfileMutable();
    if (profile == nullptr || trimmed.isEmpty() || (trimmed != profile->name && m_histories.contains(trimmed))) {
        return false;
    }
    const QString oldName = profile->name;
    profile->name = trimmed;
    profile->modifiedAtUtc = nowUtc();
    History history = m_histories.take(oldName);
    for (RadioProfile &snapshot : history.snapshots) {
        snapshot.name = trimmed;
    }
    m_histories.insert(trimmed, std::move(history));
    m_activeProfileName = trimmed;
    commitActivePreview();
    return true;
}

bool RadioProfileStore::deleteActiveProfile()
{
    if (m_activeProfileName == QLatin1String("Default") || m_profiles.size() <= 1) {
        return false;
    }
    const QString deleted = m_activeProfileName;
    m_profiles.erase(std::remove_if(m_profiles.begin(), m_profiles.end(), [&deleted](const RadioProfile &profile) {
        return profile.name == deleted;
    }), m_profiles.end());
    m_histories.remove(deleted);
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

bool RadioProfileStore::setActiveProfileName(const QString &name)
{
    for (const RadioProfile &profile : m_profiles) {
        if (profile.name == name) {
            m_activeProfileName = name;
            return true;
        }
    }
    return false;
}

bool RadioProfileStore::saveProfile(const QString &name, const RadioProfile &profile)
{
    const QString trimmed = name.trimmed();
    if (trimmed.isEmpty()) {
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
        m_histories.insert(trimmed, History{{saved}, 0});
        return true;
    }

    saved.createdAtUtc = saved.modifiedAtUtc;
    m_profiles.push_back(saved);
    ensureHistory(trimmed, saved);
    return true;
}

bool RadioProfileStore::deleteProfile(const QString &name)
{
    if (name == QLatin1String("Default") || m_profiles.size() <= 1) {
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
    m_histories.remove(name);
    if (deletingActive) {
        m_activeProfileName = m_profiles.front().name;
    }
    return true;
}

RadioProfile RadioProfileStore::defaultProfile()
{
    const QString timestamp = nowUtc();
    return {QStringLiteral("Default"), timestamp, timestamp,
            TrackScorer::defaultWeights(), TrackScorer::defaultSessionDecay(), RadioProfile::Origin::Manual};
}

bool RadioProfileStore::importProfile(const RadioProfile &profile, bool replace, bool dryRun, QString *error)
{
    QByteArray bytes;
    if (profile.origin == RadioProfile::Origin::Unknown) {
        *error = QStringLiteral("Imported profile must have a manual or learned origin.");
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
        *error = QStringLiteral("Profile already exists: %1. Explicit replace is required.").arg(profile.name);
        return false;
    }
    RadioProfileStore candidate = *this;
    if (!candidate.saveProfile(profile.name, profile) || !candidate.save()) {
        *error = QStringLiteral("Could not save imported radio profile.");
        return false;
    }
    *this = std::move(candidate);
    return true;
}

QString RadioProfileStore::storagePath()
{
    const std::filesystem::path p = std::filesystem::path(toStdString(AppPaths::configDir())) / "radio-profiles.json";
    return toQString(p.string());
}

void RadioProfileStore::restoreFactoryDefaults()
{
    m_profiles = {defaultProfile()};
    m_activeProfileName = m_profiles.front().name;
    m_histories.clear();
    ensureHistory(m_activeProfileName, m_profiles.front());
}
