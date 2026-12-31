// Radio plays at most two songs of an album in a session. The song it starts
// from and songs the listener queues count towards that.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "db/Database.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"

#include <memory>
#include <string>

class RadioAlbumLimitTest final {
public:
    NT_SUITE(RadioAlbumLimitTest)
        NT_CASE(startingSongCountsForItsAlbum)
        NT_CASE(queuedSongCountsForItsAlbum)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-radio-album-limit-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        NT_VERIFY(m_root->mkpath("music"));
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        // One artist per song, since Radio also spaces out songs by an artist.
        for (int number = 0; number < 6; ++number) addSong("Tagged", number, "release-group-1");
        for (int number = 0; number < 6; ++number) addSong("Loose", number, {});
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void startingSongCountsForItsAlbum()
    {
        startRadio(path("Tagged", 0));
        core().appendRadioBatch(4);
        NT_TRY_VERIFY_WITH_TIMEOUT(!core().m_radioTopUpInProgress, 5000);
        NT_VERIFY2(queuedFromTagged() <= 2, std::to_string(queuedFromTagged()));
    }

    void queuedSongCountsForItsAlbum()
    {
        // Added after the session is prepared, so the session does not hold it.
        startRadio(path("Loose", 0));
        addSong("Tagged", 6, "release-group-1");
        addSong("Tagged", 7, "release-group-1");
        for (int number = 6; number < 8; ++number) {
            const auto queued = core().database()->trackForPath(path("Tagged", number));
            NT_VERIFY(!queued.path.empty());
            core().player()->appendAndPlay({queued});
            NT_COMPARE(core().player()->currentTrack().path, queued.path);
        }
        core().appendRadioBatch(4);
        NT_TRY_VERIFY_WITH_TIMEOUT(!core().m_radioTopUpInProgress, 5000);
        NT_COMPARE(queuedFromTagged(), 2);
    }

private:
    AppCore &core() { return m_runtime->core(); }

    std::string path(const std::string &album, int number)
    {
        return m_root->filePathString("music") + "/" + album + " " + std::to_string(number) + ".flac";
    }

    void addSong(const std::string &album, int number, const std::string &releaseGroup)
    {
        Track track;
        track.path = path(album, number);
        track.parentDir = m_root->filePathString("music");
        track.filename = album + " " + std::to_string(number) + ".flac";
        track.title = track.filename;
        track.artistName = album + " artist " + std::to_string(number);
        track.albumArtistName = releaseGroup.empty() ? track.artistName : "Various Artists";
        track.albumTitle = album;
        track.musicBrainz.releaseGroupId = releaseGroup;
        track.durationMs = 180000;
        track.codec = "flac";
        NT_VERIFY(nt::writeFile(track.path, ""));
        NT_VERIFY2(core().database()->upsertTrack(track), core().database()->lastError());
    }

    void startRadio(const std::string &seed)
    {
        core().database()->setSetting("radio.batchSize", "1");
        NT_VERIFY(core().startRadio(seed));
        NT_TRY_VERIFY_WITH_TIMEOUT(core().player()->radioActive() && core().m_radioSession
                                       && !core().m_radioTopUpInProgress, 10000);
    }

    int queuedFromTagged()
    {
        int count = 0;
        for (const Track &track : core().player()->queue()) count += track.albumTitle == "Tagged";
        return count;
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(RadioAlbumLimitTest)
