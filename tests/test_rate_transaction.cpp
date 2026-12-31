// A star rating and its pending file write are saved together or not at all:
// without the pending row the rating stored in the file wins.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "db/Database.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <memory>
#include <string>

using muzaiten::native::Json;

class RateTransactionTest final {
public:
    NT_SUITE(RateTransactionTest)
        NT_CASE(ratingWithoutItsFileWriteIsRefused)
        NT_CASE(clearingWithoutItsFileWriteIsRefused)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-rate-transaction-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        Track track;
        track.parentDir = m_root->pathString();
        track.filename = "song.flac";
        track.path = m_path = m_root->filePathString("song.flac");
        track.title = "Song";
        track.artistName = track.albumArtistName = "Artist";
        track.albumTitle = "Album";
        track.rating0To100 = 40;
        track.codec = "flac";
        NT_VERIFY(nt::writeFile(track.path, ""));
        NT_VERIFY2(database()->upsertTrack(track), database()->lastError());
        NT_COMPARE(effectiveRating(), 40);
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void ratingWithoutItsFileWriteIsRefused()
    {
        refuse("INSERT");
        NT_VERIFY(rate(80).contains("error"));
        NT_COMPARE(effectiveRating(), 40);
        NT_VERIFY(!database()->trackRatingSnapshot(m_path).hasUserRating);

        // The connection is usable again once the store is.
        allow();
        NT_VERIFY(!rate(80).contains("error"));
        NT_COMPARE(effectiveRating(), 80);
    }

    void clearingWithoutItsFileWriteIsRefused()
    {
        NT_VERIFY(!rate(80).contains("error"));
        refuse("DELETE");
        NT_VERIFY(clearRating().contains("error"));
        NT_COMPARE(effectiveRating(), 80);

        allow();
        NT_VERIFY(!clearRating().contains("error"));
        NT_COMPARE(effectiveRating(), 40);
    }

private:
    Database *database() { return m_runtime->core().database(); }
    int effectiveRating() { return database()->trackRatingSnapshot(m_path).effectiveRating0To100; }

    Json rate(int rating)
    {
        return m_runtime->core().handleIpcCommand("rate", Json{{"path", m_path}, {"rating", rating}});
    }

    Json clearRating()
    {
        return m_runtime->core().handleIpcCommand("rate", Json{{"path", m_path}, {"clear", true}});
    }

    void run(const std::string &sql)
    {
        auto db = muzaiten::native::SqliteDb::open(m_runtime->core().databasePath());
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec(sql).has_value());
    }

    void refuse(const std::string &change)
    {
        run("CREATE TRIGGER refuse_file_write BEFORE " + change
            + " ON pending_track_rating_writes BEGIN SELECT RAISE(ABORT, 'refused'); END");
    }

    void allow() { run("DROP TRIGGER refuse_file_write"); }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    std::string m_path;
};

NT_MAIN(RateTransactionTest)
