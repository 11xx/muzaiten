// Artists and albums listed under Exclusions stay out of Radio, also when they
// are added while a session plays.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "db/Database.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace {

using muzaiten::native::Json;

} // namespace

class RadioExclusionsTest final {
public:
    NT_SUITE(RadioExclusionsTest)
        NT_CASE(excludedArtistIsNotPicked)
        NT_CASE(excludedAlbumIsNotPicked)
        NT_CASE(artistExcludedWhileRadioPlaysIsNotPicked)
        NT_CASE(preparedPickFollowsALaterExclusion)
        NT_CASE(artistRadioOpensWithAnAllowedSong)
        NT_CASE(artistRadioNeverOpensWithABlockedSong)
        NT_CASE(songBlockedDuringTheStartDoesNotOpenArtistRadio)
        NT_CASE(onlyTheRequestedArtistIsExempt)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-radio-exclusions-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        NT_VERIFY(m_root->mkpath("music"));
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        for (const char *artist : {"Seed Artist", "Kept Artist", "Other Artist", "Kept Artist feat. Other Artist"}) {
            for (int number = 0; number < 3; ++number) {
                Track track;
                track.parentDir = m_root->filePathString("music");
                track.filename = std::string(artist) + " " + std::to_string(number) + ".flac";
                track.path = track.parentDir + "/" + track.filename;
                track.title = track.filename;
                track.artistName = track.albumArtistName = artist;
                track.albumTitle = std::string(artist) + " album " + std::to_string(number);
                track.durationMs = 180000;
                track.codec = "flac";
                NT_VERIFY(nt::writeFile(track.path, ""));
                NT_VERIFY2(core().database()->upsertTrack(track), core().database()->lastError());
                if (m_seed.empty()) m_seed = track.path;
            }
        }
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
        m_seed.clear();
    }

    void excludedArtistIsNotPicked()
    {
        const std::set<std::string> everyone{
            "Kept Artist", "Kept Artist feat. Other Artist", "Other Artist", "Seed Artist"};
        NT_COMPARE(candidates(), everyone);
        exclude("artist", "other artist");
        NT_COMPARE(candidates(), (std::set<std::string>{"Kept Artist", "Seed Artist"}));
        startRadio(20);
        NT_VERIFY(core().player()->queue().size() > 1);
        NT_VERIFY(!otherArtistQueued());

        // Removing the entry lets the artist back in.
        exclude("artist", "Other Artist", true);
        NT_COMPARE(candidates(), everyone);
    }

    void excludedAlbumIsNotPicked()
    {
        for (int number = 0; number < 3; ++number) exclude("album", "Kept Artist album " + std::to_string(number));
        NT_COMPARE(candidates(),
                   (std::set<std::string>{"Kept Artist feat. Other Artist", "Other Artist", "Seed Artist"}));
    }

    void artistExcludedWhileRadioPlaysIsNotPicked()
    {
        // The session keeps the candidates it started with, and each of its
        // picks passes through here before it is queued.
        startRadio(1);
        const auto pick = [&](const char *name) {
            return core().radioSources().resolvePick(
                m_root->filePathString("music") + "/" + name + " 0.flac", {}).artistName;
        };
        NT_COMPARE(pick("Other Artist"), std::string("Other Artist"));
        exclude("artist", "Other Artist");
        NT_COMPARE(pick("Other Artist"), std::string());
        NT_COMPARE(pick("Kept Artist"), std::string("Kept Artist"));

        core().appendRadioBatch(20);
        NT_TRY_VERIFY_WITH_TIMEOUT(!core().m_radioTopUpInProgress, 5000);
        NT_VERIFY(!otherArtistQueued());
    }

    void preparedPickFollowsALaterExclusion()
    {
        startRadio(1);
        auto picks = core().proposeRadioPicks(1, {}, false);
        NT_VERIFY(!picks.empty());
        NT_VERIFY(core().canCommitRadioPick(picks.front()));
        exclude("album", picks.front().albumTitle);
        NT_VERIFY(!core().canCommitRadioPick(picks.front()));
        NT_VERIFY(!core().commitRadioPicks(picks.front()));
    }

    void artistRadioOpensWithAnAllowedSong()
    {
        // Two of the three albums are excluded, whichever would open the queue.
        for (const char *kept : {"0", "1", "2"}) {
            for (const char *number : {"0", "1", "2"})
                exclude("album", std::string("Kept Artist album ") + number, std::string_view(kept) == number);
            const auto inputs = prepareArtistRadio(core().radioSources(), "Kept Artist");
            NT_VERIFY(inputs.representative.albumTitle == std::string("Kept Artist album ") + kept
                      || inputs.representative.artistName != "Kept Artist");
        }
        exclude("artist", "Other Artist");
        const auto inputs = prepareArtistRadio(core().radioSources(), "Kept Artist");
        NT_COMPARE(inputs.representative.artistName, std::string("Kept Artist"));
    }

    void artistRadioNeverOpensWithABlockedSong()
    {
        // Each song that would open the radio is blocked in turn.
        for (int left = 3; left > 0; --left) {
            const auto inputs = prepareArtistRadio(core().radioSources(), "Kept Artist");
            NT_VERIFY(!inputs.representative.path.empty());
            NT_VERIFY(!core().radioSources().trackFlag(inputs.representative, Database::TrackFlag::NeverRadio));
            neverPick(inputs.representative.path);
        }
        NT_VERIFY(prepareArtistRadio(core().radioSources(), "Kept Artist").representative.path.empty());
    }

    void songBlockedDuringTheStartDoesNotOpenArtistRadio()
    {
        std::optional<AppCore::RadioStartOutcome> outcome;
        AppCore::RadioStartHooks hooks;
        hooks.finished = [&](AppCore::RadioStartOutcome result) { outcome = result; };
        NT_VERIFY(core().startArtistRadio("Kept Artist", std::move(hooks)));
        // The preparation ends on its own thread and waits for this one.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        for (const char *number : {"0", "1", "2"})
            neverPick(m_root->filePathString("music") + "/Kept Artist " + number + ".flac");
        NT_TRY_VERIFY_WITH_TIMEOUT(outcome.has_value(), 10000);
        NT_VERIFY(*outcome != AppCore::RadioStartOutcome::Started);
        NT_VERIFY(core().player()->queue().empty());
    }

    void onlyTheRequestedArtistIsExempt()
    {
        const std::string duet = "Kept Artist feat. Other Artist";
        const auto opener = [&] { return prepareArtistRadio(core().radioSources(), duet).representative; };
        exclude("artist", "Kept Artist");
        exclude("artist", "Other Artist");
        NT_VERIFY(!opener().path.empty());
        const std::string first = opener().albumTitle;
        exclude("album", first);
        NT_VERIFY(!opener().path.empty());
        NT_VERIFY(opener().albumTitle != first);

        const RadioSources sources = core().radioSources();
        NT_VERIFY(!sources.isExcluded("Kept Artist", {}, "Kept Artist"));
        NT_VERIFY(sources.isExcluded(duet, {}, "Kept Artist"));
    }

private:
    void neverPick(const std::string &path)
    {
        NT_VERIFY2(core().database()->setTrackFlag(path, Database::TrackFlag::NeverRadio, true),
                   core().database()->lastError());
    }

    AppCore &core() { return m_runtime->core(); }

    void exclude(const std::string &kind, const std::string &value, bool remove = false)
    {
        const Json reply = core().handleIpcCommand(
            "taste-profile-exclude", Json{{"kind", kind}, {"value", value}, {"remove", remove}});
        NT_VERIFY2(!reply.contains("error"), muzaiten::native::dumpJson(reply));
    }

    void startRadio(int batch)
    {
        core().database()->setSetting("radio.batchSize", std::to_string(batch));
        core().stopRadio();
        NT_VERIFY(core().startRadio(m_seed));
        NT_TRY_VERIFY_WITH_TIMEOUT(core().player()->radioActive() && core().m_radioSession
                                       && !core().m_radioTopUpInProgress, 10000);
    }

    std::set<std::string> candidates()
    {
        std::set<std::string> artists;
        const RadioSources sources = core().radioSources();
        for (const auto &candidate : sources.candidatePool({}, {}, {}, {})) {
            artists.insert(sources.trackForPath(candidate.path).artistName);
        }
        return artists;
    }

    bool otherArtistQueued()
    {
        return std::ranges::any_of(core().player()->queue(), [](const Track &track) {
            return track.artistName.contains("Other Artist");
        });
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    std::string m_seed;
};

NT_MAIN(RadioExclusionsTest)
