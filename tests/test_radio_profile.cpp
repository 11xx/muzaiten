#include "NativeExportPublicationFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/FilePublish.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "reco/RadioProfile.h"
#include "reco/RadioProfileExchange.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace nt::ExportPublicationFixture;
namespace native = muzaiten::native;

namespace {

std::string fromUcs4(std::u32string_view s)
{
    std::string out;
    for (char32_t cp : s) {
        native::appendUtf8(out, cp);
    }
    return out;
}

std::string replaceAll(std::string text, std::string_view from, std::string_view to)
{
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

} // namespace

class RadioProfileTest final {
public:
    NT_SUITE(RadioProfileTest)
        NT_CASE(jsonRoundTrip)
        NT_CASE(missingStorageFallsBack)
        NT_CASE(legacyWeightsSeedDefaultOnce)
        NT_CASE(corruptStorageFallsBack)
        NT_DATA_CASE(storedDecayOutsideImportLimitsUsesDefaults)
        NT_CASE(savingKeepsUnusableStorage)
        NT_CASE(writeReadRoundTrip)
        NT_CASE(historyCapsAtFiftySnapshots)
        NT_CASE(undoRedoDiscardsRedoTail)
        NT_CASE(profileManagementKeepsIndependentHistory)
        NT_CASE(exchangeRoundTrip)
        NT_DATA_CASE(exchangeRejects)
        NT_CASE(learnedConsentAndOriginSurviveEdits)
        NT_CASE(legacyOriginIsConservative)
        NT_CASE(importPreviewAndReplace)
        NT_CASE(failedImportKeepsMemoryAndStorage)
        NT_CASE(atomicExportAndConsent)
        NT_CASE(exportPublishesCompleteFile)
        NT_CASE(exportRefusesExistingSymlink)
        NT_CASE(exportReplaceKeepsLink)
        NT_CASE(exportRefusesDestinationAppearingBeforePublication)
        NT_CASE(exportRefusesSymlinkAppearingBeforePublication)
        NT_CASE(exportRefusesDestinationWithoutHardLinks)
        NT_CASE(exportReplaceIsExplicitAfterDestinationAppeared)
    NT_END_SUITE()

    void init()
    {
        NT_VERIFY(m_temp.isValid());
        m_configEnv.emplace("MUZAITEN_CONFIG_DIR", m_temp.pathString());
        std::error_code ec;
        std::filesystem::remove(RadioProfileStore::storagePath(), ec);
    }

    void cleanup()
    {
        m_configEnv.reset();
    }

    void jsonRoundTrip()
    {
        RadioProfileStore store;
        RadioProfile profile = store.activeProfile();
        profile.weights.audioWeight = 4.25;
        profile.weights.skipPenalty = -8.0;
        profile.sessionDecay.decayStartTrack = 9;
        profile.sessionDecay.decayCurve = 1.0;
        NT_VERIFY(store.setProfiles({profile}, profile.name));
        NT_VERIFY(store.save());

        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        NT_COMPARE(restored.activeProfile(), profile);
    }

    void missingStorageFallsBack()
    {
        RadioProfileStore store;
        NT_VERIFY(store.load());
        NT_COMPARE(store.profiles().size(), std::size_t{1});
        NT_COMPARE(store.activeProfileName(), std::string("Default"));
    }

    void legacyWeightsSeedDefaultOnce()
    {
        TrackScorer::Weights legacyWeights = TrackScorer::defaultWeights();
        legacyWeights.audioWeight = 4.25;

        RadioProfileStore store;
        NT_VERIFY(store.load(TrackScorer::weightsToJson(legacyWeights)));
        NT_COMPARE(store.activeProfileName(), std::string("Default"));
        NT_COMPARE(store.activeProfile().weights.audioWeight, legacyWeights.audioWeight);
        NT_VERIFY(nt::fileExists(RadioProfileStore::storagePath()));

        TrackScorer::Weights laterLegacyWeights = TrackScorer::defaultWeights();
        laterLegacyWeights.audioWeight = 9.75;
        RadioProfileStore restored;
        NT_VERIFY(restored.load(TrackScorer::weightsToJson(laterLegacyWeights)));
        NT_COMPARE(restored.activeProfile().weights.audioWeight, legacyWeights.audioWeight);
    }

    void corruptStorageFallsBack()
    {
        NT_VERIFY(writeFile(RadioProfileStore::storagePath(), "not json"));

        RadioProfileStore store;
        std::vector<std::string> warnings;
        auto prevSink = native::setLogSink([&](native::LogLevel level, std::string_view, std::string_view msg) {
            if (level == native::LogLevel::Warn) {
                warnings.emplace_back(msg);
            }
        });
        const auto restoreSink = native::makeScopeGuard([&] { native::setLogSink(std::move(prevSink)); });
        NT_VERIFY(!store.load());
        NT_VERIFY(std::ranges::any_of(warnings, [](const std::string &w) {
            return native::startsWith(w, "Ignoring malformed radio profiles: ");
        }));
        NT_COMPARE(store.profiles().size(), std::size_t{1});
        NT_COMPARE(store.activeProfileName(), std::string("Default"));
    }

    void storedDecayOutsideImportLimitsUsesDefaults_data()
    {
        nt::addRow("start-huge", std::string("decayStartTrack"), 1e18);
        nt::addRow("start-negative", std::string("decayStartTrack"), -2147483648.0);
        nt::addRow("start-fraction", std::string("decayStartTrack"), 2.5);
        nt::addRow("curve-high", std::string("decayCurve"), 40.0);
        nt::addRow("novelty-floor-high", std::string("noveltyDecayFloor"), 5000.0);
        nt::addRow("rating-floor-negative", std::string("ratingDecayFloor"), -3.0);
    }

    void storedDecayOutsideImportLimitsUsesDefaults()
    {
        const auto &[key, stored] = nt::fetch<std::string, double>();
        RadioProfileStore store;
        RadioProfile profile = store.activeProfile();
        profile.weights.audioWeight = 4.25;
        profile.sessionDecay = {17, 1.0, 0.35, 0.6};
        NT_VERIFY(store.setProfiles({profile}, profile.name));
        NT_VERIFY(store.save());

        auto document = native::parseJson(contents(RadioProfileStore::storagePath()));
        NT_VERIFY(document.has_value());
        (*document)["profiles"][0]["sessionDecay"][key] = stored;
        NT_VERIFY(writeFile(RadioProfileStore::storagePath(), native::dumpJson(*document)));

        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        const TrackScorer::RadioSessionDecay defaults = TrackScorer::defaultSessionDecay();
        const TrackScorer::RadioSessionDecay &loaded = restored.activeProfile().sessionDecay;
        NT_COMPARE(loaded.decayStartTrack, key == "decayStartTrack" ? defaults.decayStartTrack : 17);
        NT_COMPARE(loaded.decayCurve, key == "decayCurve" ? defaults.decayCurve : 1.0);
        NT_COMPARE(loaded.noveltyDecayFloor, key == "noveltyDecayFloor" ? defaults.noveltyDecayFloor : 0.35);
        NT_COMPARE(loaded.ratingDecayFloor, key == "ratingDecayFloor" ? defaults.ratingDecayFloor : 0.6);
        NT_COMPARE(restored.activeProfile().weights.audioWeight, 4.25);
    }

    void savingKeepsUnusableStorage()
    {
        // One weight this version does not know makes the whole file unusable.
        RadioProfileStore written;
        NT_VERIFY(written.createProfile("Evening", true));
        NT_VERIFY(written.save());
        const std::string path = RadioProfileStore::storagePath();
        const std::string unusable = replaceAll(contents(path), "\"genreWeight\"", "\"laterWeight\"");
        NT_VERIFY(unusable != contents(path));

        const std::string kept = path + ".damaged";
        const std::string second = kept + ".1";
        std::error_code ec;
        for (const std::string &copy : {kept, second}) {
            NT_VERIFY(writeFile(path, unusable));
            RadioProfileStore store;
            NT_VERIFY(!store.load());
            NT_COMPARE(contents(path), unusable);
            NT_VERIFY(!std::filesystem::exists(copy, ec));
            NT_VERIFY(store.createProfile("New", true));
            NT_VERIFY(store.save());
            NT_COMPARE(contents(copy), unusable);
            NT_VERIFY(store.save());

            RadioProfileStore restored;
            NT_VERIFY(restored.load());
            NT_COMPARE(restored.activeProfileName(), std::string("New"));
        }
        NT_VERIFY(!std::filesystem::exists(kept + ".2", ec));
        NT_VERIFY(std::filesystem::remove(kept, ec));
        NT_VERIFY(std::filesystem::remove(second, ec));
    }

    void writeReadRoundTrip()
    {
        RadioProfileStore store;
        RadioProfile first = store.activeProfile();
        first.name = "Warm";
        RadioProfile second = first;
        second.name = "Late night";
        second.weights.energyWeight = 2.4;
        NT_VERIFY(store.setProfiles({first, second}, second.name));
        NT_VERIFY(store.save());

        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        NT_COMPARE(restored.profiles().size(), std::size_t{2});
        NT_COMPARE(restored.activeProfileName(), second.name);
        NT_COMPARE(restored.activeProfile(), second);
    }

    void historyCapsAtFiftySnapshots()
    {
        RadioProfileStore store;
        for (int value = 0; value < 60; ++value) {
            RadioProfile profile = store.activeProfile();
            profile.weights.audioWeight = static_cast<double>(value);
            NT_VERIFY(store.previewActiveProfile(profile));
            NT_VERIFY(store.commitActivePreview());
        }
        NT_COMPARE(store.activeProfile().weights.audioWeight, 59.0);
        int undoCount = 0;
        while (store.undo()) {
            ++undoCount;
        }
        NT_COMPARE(undoCount, RadioProfileStore::HistoryLimit - 1);
        NT_COMPARE(store.activeProfile().weights.audioWeight, 10.0);
    }

    void undoRedoDiscardsRedoTail()
    {
        RadioProfileStore store;
        for (double value : {1.0, 2.0}) {
            RadioProfile profile = store.activeProfile();
            profile.weights.energyWeight = value;
            NT_VERIFY(store.previewActiveProfile(profile));
            NT_VERIFY(store.commitActivePreview());
        }
        NT_VERIFY(store.undo());
        NT_COMPARE(store.activeProfile().weights.energyWeight, 1.0);
        RadioProfile profile = store.activeProfile();
        profile.weights.energyWeight = 3.0;
        NT_VERIFY(store.previewActiveProfile(profile));
        NT_VERIFY(store.commitActivePreview());
        NT_VERIFY(!store.canRedo());
        NT_COMPARE(store.activeProfile().weights.energyWeight, 3.0);
    }

    void profileManagementKeepsIndependentHistory()
    {
        RadioProfileStore store;
        RadioProfile defaultProfile = store.activeProfile();
        defaultProfile.weights.tempoWeight = 2.0;
        NT_VERIFY(store.previewActiveProfile(defaultProfile));
        NT_VERIFY(store.commitActivePreview());
        NT_VERIFY(store.createProfile("Driving", true));
        NT_COMPARE(store.activeProfileName(), std::string("Driving"));
        RadioProfile driving = store.activeProfile();
        driving.weights.energyWeight = 4.0;
        NT_VERIFY(store.previewActiveProfile(driving));
        NT_VERIFY(store.commitActivePreview());
        NT_VERIFY(store.setActiveProfileName("Default"));
        NT_COMPARE(store.activeProfile().weights.tempoWeight, 2.0);
        NT_VERIFY(store.undo());
        NT_COMPARE(store.activeProfile().weights.tempoWeight, TrackScorer::defaultWeights().tempoWeight);
        NT_VERIFY(store.setActiveProfileName("Driving"));
        NT_COMPARE(store.activeProfile().weights.energyWeight, 4.0);
        NT_VERIFY(store.undo());
        NT_COMPARE(store.activeProfile().weights.energyWeight, TrackScorer::defaultWeights().energyWeight);
    }

    void exchangeRoundTrip()
    {
        RadioProfile profile = RadioProfileStore::defaultProfile();
        profile.name = fromUcs4(U"Evening \U0001F319 \U0001D400");
        profile.weights.audioWeight = 4.25;
        profile.sessionDecay = {17, 1.0, 0.35, 0.6};
        std::string first;
        std::string error;
        NT_VERIFY2(RadioProfileExchange::encode(profile, false, &first, &error), error);
        RadioProfile parsed;
        NT_VERIFY2(RadioProfileExchange::parse(first, &parsed, &error), error);
        NT_COMPARE(parsed.origin, RadioProfile::Origin::Manual);
        NT_COMPARE(parsed.sessionDecay.decayStartTrack, 17);
        NT_COMPARE(parsed.sessionDecay.decayCurve, 1.0);
        NT_COMPARE(parsed.sessionDecay.noveltyDecayFloor, 0.35);
        NT_COMPARE(parsed.sessionDecay.ratingDecayFloor, 0.6);
        NT_VERIFY(parsed.createdAtUtc.empty());
        std::string second;
        NT_VERIFY(RadioProfileExchange::encode(parsed, false, &second, &error));
        NT_COMPARE(first, second);
        auto doc = native::parseJsonObject(first);
        NT_VERIFY2(doc.has_value(), doc ? "" : doc.error());
        NT_COMPARE(doc->size(), std::size_t{6});
    }

    void exchangeRejects_data()
    {
        std::string valid;
        std::string error;
        NT_VERIFY(RadioProfileExchange::encode(RadioProfileStore::defaultProfile(), false, &valid, &error));
        auto parsedOriginal = native::parseJsonObject(valid);
        NT_VERIFY2(parsedOriginal.has_value(), parsedOriginal ? "" : parsedOriginal.error());
        const native::Json original = std::move(*parsedOriginal);

        const auto root = [&original](std::string_view key, native::Json value) {
            native::Json changed = original;
            changed[key] = std::move(value);
            return native::dumpJson(changed, 2);
        };
        nt::addRow("format", root("format", "other"));
        nt::addRow("version", root("version", 2));
        nt::addRow("fractional-version", root("version", 1.5));
        nt::addRow("string-version", root("version", "1"));
        nt::addRow("unknown-root-key", root("history", native::Json::array()));
        nt::addRow("empty-name", root("name", ""));
        nt::addRow("trimmed-name", root("name", " name "));
        nt::addRow("long-name", root("name", std::string(201, 'a')));
        nt::addRow("control-name", root("name", "name\nline"));
        nt::addRow("invisible-name", root("name", "Default" + fromUcs4(U"\u200B")));
        nt::addRow("bidi-name", root("name", "Default" + fromUcs4(U"\u202E")));
        nt::addRow("supplementary-tag-language", root("name", fromUcs4(U"Default\U000E0001")));
        nt::addRow("supplementary-tag-letter", root("name", fromUcs4(U"Default\U000E0041")));
        nt::addRow("supplementary-shorthand-format", root("name", fromUcs4(U"Default\U0001BCA0")));
        nt::addRow("unpaired-high-surrogate", replaceAll(valid, "\"Default\"", "\"Default\\uD800\""));
        nt::addRow("unpaired-low-surrogate", replaceAll(valid, "\"Default\"", "\"Default\\uDC00\""));
        nt::addRow("unknown-origin", root("origin", "unknown"));
        nt::addRow("null-weights", root("weights", nullptr));
        for (const std::string_view section : {"weights", "sessionDecay"}) {
            native::Json nested = native::getObjectOrEmpty(original, section);
            nested["unknown"] = 1;
            nt::addRow(std::string(section) + "-unknown", root(section, nested));
            nested = native::getObjectOrEmpty(original, section);
            const auto keys = native::objectKeys(nested);
            NT_VERIFY(!keys.empty());
            nested.erase(keys.front());
            nt::addRow(std::string(section) + "-missing", root(section, nested));
        }
        native::Json weights = native::getObjectOrEmpty(original, "weights");
        weights["genreWeight"] = -1.0;
        nt::addRow("negative-weight", root("weights", weights));
        weights["genreWeight"] = "3";
        nt::addRow("string-weight", root("weights", weights));
        const auto decay = [&original, &root](std::string_view key, native::Json value) {
            native::Json nested = native::getObjectOrEmpty(original, "sessionDecay");
            nested[key] = std::move(value);
            return root("sessionDecay", std::move(nested));
        };
        nt::addRow("start-zero", decay("decayStartTrack", 0));
        nt::addRow("start-large", decay("decayStartTrack", 1001));
        nt::addRow("start-fraction", decay("decayStartTrack", 1.5));
        nt::addRow("curve-range", decay("decayCurve", 2.0));
        nt::addRow("floor-range", decay("noveltyDecayFloor", -0.1));
        nt::addRow("floor-null", decay("ratingDecayFloor", nullptr));
        nt::addRow("nan", replaceAll(valid, "\"decayCurve\": 0", "\"decayCurve\": NaN"));
        nt::addRow("infinity", replaceAll(valid, "\"decayCurve\": 0", "\"decayCurve\": 1e999"));
        nt::addRow("truncated", valid.substr(0, valid.size() / 2));
        nt::addRow("oversize", valid + std::string(RadioProfileExchange::MaximumBytes, ' '));
        nt::addRow("duplicate", replaceAll(valid, "\"version\": 1", "\"version\": 2, \"version\": 1"));
        nt::addRow("escaped-duplicate", replaceAll(valid, "\"version\": 1", "\"version\": 2, \"vers\\u0069on\": 1"));
        nt::addRow("invalid-utf8", replaceAll(valid, "Default", std::string(1, '\xff')));
    }

    void exchangeRejects()
    {
        const auto &bytes = nt::fetch<std::string>();
        RadioProfileStore store;
        NT_VERIFY(store.save());
        const auto before = contents(RadioProfileStore::storagePath());
        RadioProfile parsed = store.activeProfile();
        const RadioProfile original = parsed;
        std::string error;
        NT_VERIFY(!RadioProfileExchange::parse(bytes, &parsed, &error));
        NT_VERIFY(!error.empty());
        NT_COMPARE(parsed, original);
        NT_COMPARE(contents(RadioProfileStore::storagePath()), before);
    }

    void learnedConsentAndOriginSurviveEdits()
    {
        RadioProfileStore store;
        RadioProfile profile = store.activeProfile();
        profile.origin = RadioProfile::Origin::Learned;
        NT_VERIFY(store.saveProfile("Learned", profile));
        NT_VERIFY(store.setActiveProfileName("Learned"));
        NT_VERIFY(store.renameActiveProfile("Renamed"));
        NT_VERIFY(store.createProfile("Copy", true));
        profile = store.activeProfile();
        profile.weights.energyWeight = 4.0;
        NT_VERIFY(store.previewActiveProfile(profile));
        NT_VERIFY(store.commitActivePreview());
        NT_VERIFY(store.save());
        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        NT_COMPARE(restored.activeProfile().origin, RadioProfile::Origin::Learned);
        std::string bytes;
        std::string error;
        NT_VERIFY(!RadioProfileExchange::encode(restored.activeProfile(), false, &bytes, &error));
        NT_VERIFY(RadioProfileExchange::encode(restored.activeProfile(), true, &bytes, &error));
        NT_VERIFY(restored.resetActiveProfile());
        NT_COMPARE(restored.activeProfile().origin, RadioProfile::Origin::Manual);
        NT_VERIFY(restored.undo());
        NT_COMPARE(restored.activeProfile().origin, RadioProfile::Origin::Learned);
        profile.origin = RadioProfile::Origin::Manual;
        profile.weights.genreWeight = std::numeric_limits<double>::quiet_NaN();
        NT_VERIFY(!RadioProfileExchange::encode(profile, false, &bytes, &error));
    }

    void legacyOriginIsConservative()
    {
        RadioProfileStore store;
        NT_VERIFY(store.createProfile("learned-20260101", false));
        NT_VERIFY(store.save());
        const auto storagePath = RadioProfileStore::storagePath();
        const auto raw = nt::readFile(storagePath);
        NT_VERIFY(raw.has_value());
        auto parsedRoot = native::parseJsonObject(*raw);
        NT_VERIFY2(parsedRoot.has_value(), parsedRoot ? "" : parsedRoot.error());
        native::Json root = std::move(*parsedRoot);

        native::Json profiles = native::Json::array();
        if (const auto *arr = native::getArray(root, "profiles")) {
            for (const native::Json &value : *arr) {
                native::Json entry = value;
                entry.erase("origin");
                profiles.push_back(std::move(entry));
            }
        }
        root["profiles"] = std::move(profiles);
        root.erase("histories");
        NT_VERIFY(writeFile(storagePath, native::dumpJson(root, 2)));

        NT_VERIFY(store.load());
        NT_COMPARE(store.activeProfile().origin, RadioProfile::Origin::Learned);
        NT_VERIFY(store.setActiveProfileName("Default"));
        NT_COMPARE(store.activeProfile().origin, RadioProfile::Origin::Unknown);
        std::string bytes;
        std::string error;
        NT_VERIFY(!RadioProfileExchange::encode(store.activeProfile(), false, &bytes, &error));
        NT_VERIFY(RadioProfileExchange::encode(store.activeProfile(), true, &bytes, &error));
        auto exported = native::parseJsonObject(bytes);
        NT_VERIFY2(exported.has_value(), exported ? "" : exported.error());
        NT_COMPARE(native::getString(*exported, "origin"), std::string("learned"));
        NT_VERIFY(store.save());
        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        NT_COMPARE(restored.activeProfile().origin, RadioProfile::Origin::Unknown);
    }

    void importPreviewAndReplace()
    {
        RadioProfileStore store;
        NT_VERIFY(store.save());
        RadioProfile imported = store.activeProfile();
        imported.weights.audioWeight = 8.0;
        imported.sessionDecay = {12, 1.0, 0.4, 0.7};
        std::string error;
        const std::string before = contents(RadioProfileStore::storagePath());
        const RadioProfile original = store.activeProfile();
        NT_VERIFY(store.importProfile(imported, false, true, &error));
        NT_COMPARE(store.activeProfile(), original);
        NT_VERIFY(!store.importProfile(imported, false, false, &error));
        NT_COMPARE(store.activeProfile(), original);
        NT_COMPARE(contents(RadioProfileStore::storagePath()), before);
        NT_VERIFY(store.importProfile(imported, true, false, &error));
        NT_COMPARE(store.activeProfileName(), original.name);
        NT_COMPARE(store.activeProfile().weights.audioWeight, 8.0);
        RadioProfileStore restored;
        NT_VERIFY(restored.load());
        std::string first;
        std::string second;
        NT_VERIFY(RadioProfileExchange::encode(imported, false, &first, &error));
        NT_VERIFY(RadioProfileExchange::encode(restored.activeProfile(), false, &second, &error));
        NT_COMPARE(first, second);
        imported.name = "Other";
        NT_VERIFY(store.importProfile(imported, false, false, &error));
        NT_COMPARE(store.activeProfileName(), original.name);
    }

    void failedImportKeepsMemoryAndStorage()
    {
        RadioProfileStore store;
        const RadioProfile original = store.activeProfile();
        const std::filesystem::path storePath = RadioProfileStore::storagePath();
        std::error_code ec;
        NT_VERIFY(std::filesystem::create_directory(storePath, ec));
        RadioProfile imported = original;
        imported.name = "Other";
        std::string error;
        std::vector<std::string> warnings;
        auto prevSink = native::setLogSink([&](native::LogLevel level, std::string_view, std::string_view msg) {
            if (level == native::LogLevel::Warn) {
                warnings.emplace_back(msg);
            }
        });
        const auto restoreSink = native::makeScopeGuard([&] { native::setLogSink(std::move(prevSink)); });
        NT_VERIFY(!store.importProfile(imported, false, false, &error));
        NT_VERIFY(std::ranges::any_of(warnings, [](const std::string &w) {
            return native::startsWith(w, "Could not save radio profiles: ");
        }));
        NT_COMPARE(store.activeProfile(), original);
        NT_COMPARE(store.profiles().size(), std::size_t{1});
        NT_VERIFY(std::filesystem::is_directory(storePath, ec));
        NT_VERIFY(std::filesystem::remove(storePath, ec));
    }

    void atomicExportAndConsent()
    {
        const auto path = m_temp.filePath("exchange.json");
        const std::string pathStd = path.string();
        std::error_code ec;
        std::filesystem::remove(path, ec);
        RadioProfile profile = RadioProfileStore::defaultProfile();
        std::string error;
        NT_VERIFY(RadioProfileExchange::write(pathStd, profile, false, false, &error));
        const std::string before = contents(path);
        profile.origin = RadioProfile::Origin::Learned;
        NT_VERIFY(!RadioProfileExchange::write(pathStd, profile, false, true, &error));
        NT_VERIFY(!RadioProfileExchange::write(pathStd, profile, true, false, &error));
        NT_COMPARE(contents(path), before);
        NT_VERIFY(RadioProfileExchange::write(pathStd, profile, true, true, &error));
        RadioProfile read;
        NT_VERIFY(RadioProfileExchange::read(pathStd, &read, &error));
        NT_COMPARE(read.origin, RadioProfile::Origin::Learned);
    }

    void exportPublishesCompleteFile()
    {
        NT_VERIFY(m_temp.mkpath("publish"));
        const auto directory = m_temp.filePath("publish");
        const auto path = directory / "export.json";
        const RadioProfile profile = RadioProfileStore::defaultProfile();
        std::string error;
        std::string expected;
        NT_VERIFY(RadioProfileExchange::encode(profile, false, &expected, &error));
        NT_VERIFY(RadioProfileExchange::write(path.string(), profile, false, false, &error));
        NT_COMPARE(contents(path), expected);
        NT_COMPARE(permissionBits(path), referencePermissionBits(m_temp.filePath("reference")));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void exportRefusesExistingSymlink()
    {
        NT_VERIFY(m_temp.mkpath("symlink"));
        const auto directory = m_temp.filePath("symlink");
        const auto path = directory / "export.json";
        const auto target = directory / "target.json";
        NT_VERIFY(writeFile(target, foreignContent));
        NT_VERIFY(makeSymlink(target, path));
        std::string error;
        NT_VERIFY(!RadioProfileExchange::write(path.string(), RadioProfileStore::defaultProfile(), false, false, &error));
        NT_COMPARE(error, std::string("Export file already exists. Explicit replace is required."));
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_symlink(path, ec));
        NT_COMPARE(contents(target), std::string(foreignContent));
    }

    void exportReplaceKeepsLink()
    {
        NT_VERIFY(m_temp.mkpath("replace-link"));
        const auto directory = m_temp.filePath("replace-link");
        const auto target = directory / "target.json";
        const auto dangling = directory / "dangling.json";
        const auto path = directory / "export.json";
        NT_VERIFY(writeFile(target, foreignContent));
        NT_VERIFY(makeSymlink(target, path));
        NT_VERIFY(makeSymlink(directory / "missing.json", dangling));
        for (const auto &link : {path, dangling}) {
            std::string error;
            NT_VERIFY(!RadioProfileExchange::write(link.string(), RadioProfileStore::defaultProfile(), false, true, &error));
            NT_COMPARE(error, std::string("Export needs a regular file destination. Links are not replaced."));
            std::error_code ec;
            NT_VERIFY(std::filesystem::is_symlink(link, ec));
        }
        NT_COMPARE(contents(target), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"dangling.json", "export.json", "target.json"}));
    }

    void exportRefusesDestinationAppearingBeforePublication()
    {
        NT_VERIFY(m_temp.mkpath("late-file"));
        const auto directory = m_temp.filePath("late-file");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        std::string error;
        NT_VERIFY(!RadioProfileExchange::write(path.string(), RadioProfileStore::defaultProfile(), false, false, &error));
        NT_COMPARE(error, std::string("Export file already exists. Explicit replace is required."));
        NT_COMPARE(contents(path), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void exportRefusesSymlinkAppearingBeforePublication()
    {
        NT_VERIFY(m_temp.mkpath("late-symlink"));
        const auto directory = m_temp.filePath("late-symlink");
        const auto path = directory / "export.json";
        const auto target = directory / "target.json";
        NT_VERIFY(writeFile(target, foreignContent));
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path, target] { NT_VERIFY(makeSymlink(target, path)); });
        std::string error;
        NT_VERIFY(!RadioProfileExchange::write(path.string(), RadioProfileStore::defaultProfile(), false, false, &error));
        NT_COMPARE(error, std::string("Export file already exists. Explicit replace is required."));
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_symlink(path, ec));
        NT_COMPARE(contents(target), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json", "target.json"}));
    }

    void exportRefusesDestinationWithoutHardLinks()
    {
        NT_VERIFY(m_temp.mkpath("late-fallback"));
        const auto directory = m_temp.filePath("late-fallback");
        const auto path = directory / "export.json";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        std::string error;
        NT_VERIFY(!RadioProfileExchange::write(path.string(), RadioProfileStore::defaultProfile(), false, false, &error));
        NT_COMPARE(error, std::string("Export file already exists. Explicit replace is required."));
        NT_COMPARE(contents(path), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

    void exportReplaceIsExplicitAfterDestinationAppeared()
    {
        NT_VERIFY(m_temp.mkpath("late-replace"));
        const auto directory = m_temp.filePath("late-replace");
        const auto path = directory / "export.json";
        const RadioProfile profile = RadioProfileStore::defaultProfile();
        std::string error;
        std::string expected;
        NT_VERIFY(RadioProfileExchange::encode(profile, false, &expected, &error));
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        NT_VERIFY(RadioProfileExchange::write(path.string(), profile, false, true, &error));
        NT_COMPARE(contents(path), expected);
        NT_COMPARE(entries(directory), (std::vector<std::string>{"export.json"}));
    }

private:
    nt::TempDir m_temp{"radio-profile-"};
    std::optional<nt::ScopedEnv> m_configEnv;
};

NT_MAIN(RadioProfileTest)
