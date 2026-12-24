#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "reco/RadioSession.h"
#include "reco/TasteProfile.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

extern char **environ;

namespace {

using muzaiten::native::Json;

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = url; m_state = State::Playing; }
    void prepareNext(const std::string &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }
private:
    std::string m_source;
    State m_state = State::Stopped;
};

Json savedState(AppCore &core)
{
    const std::string val = core.settings()->setting("radio.session.state");
    const auto parsed = muzaiten::native::parseJsonObject(val);
    return parsed ? *parsed : Json::object();
}

} // namespace

class TasteRadioAppCoreTest final {
public:
    NT_SUITE(TasteRadioAppCoreTest)
        NT_CASE(startRestoreStop)
        NT_CASE(nearLimitSeedThatGrowsUnderAliases)
        NT_DATA_CASE(malformedState)
    NT_END_SUITE()

    void initTestCase()
    {
        std::vector<std::string> toUnset;
        if (environ != nullptr) {
            for (char **p = environ; *p != nullptr; ++p) {
                const std::string_view entry(*p);
                const std::size_t eq = entry.find('=');
                if (eq == std::string_view::npos) {
                    continue;
                }
                const std::string_view key = entry.substr(0, eq);
                if (key.starts_with("MUZAITEN_") && key != "MUZAITEN_TASTE_EVIDENCE") {
                    toUnset.emplace_back(key);
                }
            }
        }
        for (const std::string &key : toUnset) {
            ::unsetenv(key.c_str());
        }
    }

    void init()
    {
        const char *evidenceEnv = std::getenv("MUZAITEN_TASTE_EVIDENCE");
        const std::string evidence = evidenceEnv != nullptr ? std::string(evidenceEnv) : std::string{};
        if (evidence.empty()) {
            m_root = std::make_unique<nt::TempDir>("taste-core-");
        } else {
            m_root = std::make_unique<nt::TempDir>(nt::TempDir::createIn(evidence, "core-"));
            m_root->setAutoRemove(false);
        }
        NT_VERIFY(m_root->isValid());
        ::setenv("MUZAITEN_STATE_ROOT", m_root->pathString().c_str(), 1);
    }

    void startRestoreStop()
    {
        TasteProfile source;
        source.genres = {{"bebop", 0.6}, {"noise", 0.4}};
        std::string error;
        const std::string nameStd = "Named source seed";
        std::vector<Track> queue;
        Json saved = Json::object();
        {
            nt::RuntimeFixture runtime([] { return new FakePlayback; });
            NT_VERIFY2(runtime.start(), runtime.startupError());
            AppCore &core = runtime.core();
            NT_VERIFY(core.directDevices() == nullptr);
            NT_VERIFY(m_root->mkpath("music"));
            for (int i = 0; i < 16; ++i) {
                Track track;
                const std::string rel = "music/" + std::to_string(i) + ".flac";
                const auto fullPath = m_root->filePath(rel);
                track.path = fullPath.string();
                track.parentDir = m_root->filePathString("music");
                track.filename = fullPath.filename().string();
                track.title = "Synthetic track " + std::to_string(i);
                track.artistName = track.albumArtistName = "Synthetic artist " + std::to_string(i);
                track.albumTitle = "Synthetic album " + std::to_string(i);
                track.durationMs = 180000;
                track.codec = "flac";
                MetadataBlob::FullMetadata metadata;
                metadata.tags.emplace("GENRE", std::vector<std::string>{"Bebop"});
                const auto encoded = MetadataBlob::encode(metadata);
                track.fullMetadataBlob = encoded.data;
                track.fullMetadataRawSize = encoded.rawSize;
                NT_VERIFY(m_root->writeFile(rel, "fake playback fixture\n"));
                NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError());
            }
            NT_VERIFY(core.database()->setGenreAlias("bebop", "rock'n'roll"));
            NT_VERIFY(core.database()->setGenreAlias("noise", "noise/drone"));
            core.database()->setSetting("radio.exploration", "0");
            core.database()->setSetting("radio.batchSize", "2");
            // No refill: the opening batch is the whole queue once the start settles.
            core.setRadioRefillThreshold(0);
            NT_VERIFY2(TasteProfiles::importProfile(nameStd, source, false, false, &error), error);
            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.handleIpcCommand("start-taste-radio", Json::object()).contains("error"));
            NT_COMPARE(muzaiten::native::getString(core.handleIpcCommand("start-taste-radio",
                         Json{{"name", nameStd}}), "radio"), std::string("started"));
            NT_TRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive() && !core.radioLoading(), 10000);
            NT_COMPARE(core.activeTasteSeedName(), nameStd);
            queue = core.player()->queue();
            NT_COMPARE(queue.size(), std::size_t{2});
            saved = savedState(core);
            NT_COMPARE(muzaiten::native::getString(saved, "kind"), std::string("taste"));
            const auto *seed = muzaiten::native::getObject(saved, "tasteSeed");
            NT_VERIFY(seed != nullptr);
            NT_COMPARE(muzaiten::native::getString(*seed, "name"), nameStd);
            const auto *profileObj = muzaiten::native::getObject(*seed, "profile");
            NT_VERIFY(profileObj != nullptr);
            TasteProfile canonical;
            const std::string seedBytes = muzaiten::native::dumpJson(*profileObj, 4);
            NT_VERIFY(TasteProfiles::parse(seedBytes, &canonical, &error));
            NT_VERIFY(canonical.genres == (std::map<std::string, double>{{"rock'n'roll", 1.0}}));
            for (const Track &track : queue) {
                NT_VERIFY(core.radioPickReason(track.path).contains(nameStd));
            }
            NT_VERIFY(m_root->writeFile("saved-session.json", muzaiten::native::dumpJson(saved, 4)));
            NT_VERIFY(TasteProfiles::remove(nameStd, &error));
            NT_COMPARE(core.activeTasteSeedName(), nameStd);
        }
        {
            nt::RuntimeFixture runtime([] { return new FakePlayback; });
            NT_VERIFY2(runtime.start(), runtime.startupError());
            AppCore &core = runtime.core();
            core.player()->resetQueue(queue, 0);
            core.maybeRestoreRadioSession();
            NT_TRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
            NT_COMPARE(core.activeTasteSeedName(), nameStd);
            const auto *seed = muzaiten::native::getObject(saved, "tasteSeed");
            NT_VERIFY(seed != nullptr);
            const auto *savedProfileObj = muzaiten::native::getObject(*seed, "profile");
            NT_VERIFY(savedProfileObj != nullptr);
            const auto restoredProfileObj = muzaiten::native::parseJsonObject(core.m_radioSession->tasteProfileBytes());
            NT_VERIFY(restoredProfileObj.has_value());
            NT_VERIFY(*restoredProfileObj == *savedProfileObj);
            const auto picks = core.m_radioSession->nextTracks(1, {}, [&core](const std::string &path) {
                return core.database()->trackForPath(path);
            });
            NT_COMPARE(picks.size(), std::size_t{1});
            NT_VERIFY(core.radioPickReason(picks.front().path).contains(nameStd));
            core.recordRadioPicks(picks);
            NT_VERIFY(runtime.flushHistory());
            const auto history = core.listenHistory()->radioPickEvents();
            NT_VERIFY(!history.empty());
            for (const auto &event : history) {
                NT_VERIFY(std::ranges::any_of(event.components, [&nameStd](const auto &component) {
                    return component.name == "taste seed: " + nameStd;
                }));
            }
            core.stopRadio();
            NT_VERIFY(!core.player()->radioActive());
            NT_VERIFY(core.activeTasteSeedName().empty());
            NT_VERIFY(core.settings()->setting("radio.session.state").empty());
            NT_COMPARE(core.startTasteRadio(nameStd), AppCore::TasteRadioStart::Unavailable);
            NT_VERIFY(runtime.flushHistory());
            NT_COMPARE(core.listenHistory()->radioPickEvents().size(), history.size());
        }
    }

    void nearLimitSeedThatGrowsUnderAliases()
    {
        std::string error;
        // 256 two-byte-letter genres at exactly representable 1/256 shares, padded
        // with decades until the accepted profile sits just under the bound.
        // Aliasing one genre to a placeholder drops it, and renormalizing 255
        // shares to 1/255 lengthens every remaining number.
        constexpr std::array<std::string_view, 24> letters = {
            "\xce\xb1", "\xce\xb2", "\xce\xb3", "\xce\xb4", "\xce\xb5", "\xce\xb6",
            "\xce\xb7", "\xce\xb8", "\xce\xb9", "\xce\xba", "\xce\xbb", "\xce\xbc",
            "\xce\xbd", "\xce\xbe", "\xce\xbf", "\xcf\x80", "\xcf\x81", "\xcf\x83",
            "\xcf\x84", "\xcf\x85", "\xcf\x86", "\xcf\x87", "\xcf\x88", "\xcf\x89",
        };
        TasteProfile seed;
        for (int i = 0; i < 256; ++i) {
            std::string label;
            label.reserve(200);
            label.append(letters[static_cast<std::size_t>(i / 24)]);
            label.append(letters[static_cast<std::size_t>(i % 24)]);
            for (int pad = 0; pad < 98; ++pad) {
                label.append(letters[0]);
            }
            seed.genres.emplace(std::move(label), 1.0 / 256.0);
        }
        std::string accepted;
        for (int decades = 1; decades <= 199; ++decades) {
            TasteProfile candidate = seed;
            candidate.decades.clear();
            for (int i = 0; i < decades; ++i) {
                candidate.decades.insert_or_assign(std::to_string(1000 + 10 * i), 1.0 / decades);
            }
            std::string bytes;
            if (!TasteProfiles::encode(candidate, &bytes, &error)) {
                break;
            }
            accepted = bytes;
            seed.decades = candidate.decades;
        }
        NT_VERIFY2(!accepted.empty(), error);
        const std::string dropped = seed.genres.begin()->first;
        const TasteProfile canonical = TasteProfiles::withAliases(seed, {{dropped, "other"}});
        NT_COMPARE(canonical.genres.size(), std::size_t{255});
        std::string renormalized;
        NT_VERIFY(!TasteProfiles::encode(canonical, &renormalized, &error));
        std::fprintf(stderr, "accepted %lld bytes; renormalized under the alias: %s\n",
                     static_cast<long long>(accepted.size()), error.c_str());
        NT_VERIFY(static_cast<std::int64_t>(accepted.size()) <= TasteProfiles::MaximumBytes);
        NT_VERIFY(!TasteProfiles::exceedsBound(seed));
        NT_VERIFY(TasteProfiles::exceedsBound(canonical));

        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());

        AppCore &core = runtime.core();
        NT_VERIFY(m_root->mkpath("music"));
        for (int i = 0; i < 4; ++i) {
            Track track;
            const std::string rel = "music/" + std::to_string(i) + ".flac";
            const auto fullPath = m_root->filePath(rel);
            track.path = fullPath.string();
            track.parentDir = m_root->filePathString("music");
            track.filename = fullPath.filename().string();
            track.title = "Synthetic track " + std::to_string(i);
            track.artistName = track.albumArtistName = "Synthetic artist " + std::to_string(i);
            track.albumTitle = "Synthetic album " + std::to_string(i);
            track.durationMs = 180000;
            track.codec = "flac";
            NT_VERIFY(m_root->writeFile(rel, "fake playback fixture\n"));
            NT_VERIFY2(core.database()->upsertTrack(track), core.database()->lastError());
        }
        core.database()->setSetting("radio.batchSize", "2");
        const std::string name = "Near the bound";
        NT_VERIFY2(TasteProfiles::importProfile(name, seed, false, false, &error), error);
        const auto start = [&core, &name] {
            return muzaiten::native::getString(core.handleIpcCommand("start-taste-radio",
                Json{{"name", name}}), "radio");
        };
        // Control: without the alias the same seed starts.
        NT_COMPARE(start(), std::string("started"));
        NT_TRY_VERIFY_WITH_TIMEOUT(core.player()->radioActive(), 10000);
        core.stopRadio();
        NT_VERIFY(!core.player()->radioActive());
        const std::vector<Track> queue = core.player()->queue();

        NT_VERIFY(core.database()->setGenreAlias(dropped, "other"));
        NT_COMPARE(start(), std::string("taste-seed-too-large"));
        NT_VERIFY(!core.player()->radioActive());
        NT_VERIFY(core.activeTasteSeedName().empty());
        NT_COMPARE(core.player()->queue().size(), queue.size());
        NT_VERIFY(core.settings()->setting("radio.session.state").empty());
        NT_COMPARE(muzaiten::native::getString(core.handleIpcCommand("start-taste-radio",
                                       Json{{"name", "Absent seed"}}), "radio"),
                   std::string("unavailable-taste-seed"));
    }

    void malformedState_data()
    {
        const Json valid = Json::object({
            {"format", "muzaiten-taste-profile"},
            {"version", 1},
            {"genres", Json::object({{"jazz", 1.0}})},
            {"features", Json::object()},
        });
        nt::addRow("missing", Json::object());
        nt::addRow("wrong-type", Json("seed"));
        nt::addRow("bad-name", Json::object({{"name", "bad/name"}, {"profile", valid}}));
        const std::array<std::tuple<const char *, const char *, Json>, 3> cases = {
            std::tuple{"version", "version", Json(2)},
            std::tuple{"shares", "genres", Json::object({{"jazz", 0.7}})},
            std::tuple{"quartiles", "features", Json::object({
                {"energy", Json::object({{"q25", 0.8}, {"q50", 0.4}, {"q75", 0.6}})},
            })},
        };
        for (const auto &[label, key, value] : cases) {
            Json bad = valid;
            bad[key] = value;
            nt::addRow(label, Json::object({{"name", "Seed"}, {"profile", std::move(bad)}}));
        }
    }

    void malformedState()
    {
        const auto &seed = nt::fetch<Json>();
        const Json state = Json::object({
            {"active", true},
            {"kind", "taste"},
            {"tasteSeed", seed},
        });
        {
            SettingsStore saved(m_root->filePathString("state/state.sqlite"));
            NT_VERIFY(saved.isOpen());
            NT_VERIFY(saved.setSetting("radio.session.state", muzaiten::native::dumpJson(state, 4)));
            NT_VERIFY(nt::RuntimeFixture::flushSettings(saved));
        }
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        AppCore &core = runtime.core();
        NT_TRY_VERIFY_WITH_TIMEOUT(core.settings()->setting("radio.session.state").empty(), 10000);
        NT_VERIFY(!core.player()->radioActive());
        NT_VERIFY(core.activeTasteSeedName().empty());
    }

private:
    std::unique_ptr<nt::TempDir> m_root;
};

NT_MAIN(TasteRadioAppCoreTest)
