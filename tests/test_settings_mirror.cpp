#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <sys/epoll.h>
#include <unistd.h>

namespace {

std::string readSettingFromSqlite(const std::filesystem::path &dbPath, std::string_view key)
{
    std::string value;
    auto db = muzaiten::native::SqliteDb::open(dbPath);
    if (db) {
        if (auto q = db->prepare("SELECT value FROM settings WHERE key = ?")) {
            (void)q->bind(1, key);
            if (auto row = q->step(); row && *row) {
                value = q->columnText(0);
            }
        }
    }
    return value;
}

bool flushMirror(const std::shared_ptr<SettingsMirror> &mirror)
{
    bool done = false;
    bool ok = false;
    mirror->flush({}, [&](bool result) {
        ok = result;
        done = true;
    });
    return nt::waitFor([&] { return done; }, 5000) && ok;
}

void stopMirror(const std::shared_ptr<SettingsMirror> &mirror)
{
    bool stopped = false;
    auto conn = mirror->stopped.connectScoped([&stopped] { stopped = true; });
    mirror->stop();
    NT_VERIFY(nt::waitFor([&] { return stopped; }, 5000));
}

} // namespace

class SettingsMirrorTest final {
public:
    NT_SUITE(SettingsMirrorTest)
        NT_CASE(qtEventLoopBridgeDrivesPostTimerAndFd)
        NT_CASE(persistSettingDoesNotRevertWhenUnrelatedDebouncedWriteFollows)
        NT_CASE(newerSetSettingWinsOverInFlightPersistSetting)
    NT_END_SUITE()

    void qtEventLoopBridgeDrivesPostTimerAndFd()
    {
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        NT_COMPARE(muzaiten::native::EventLoop::current(), &loop);

        bool postedRan = false;
        loop.post([&postedRan] { postedRan = true; });
        NT_VERIFY(nt::waitFor([&] { return postedRan; }, 2000));

        int timerTicks = 0;
        muzaiten::native::NativeTimer oneShot(loop);
        oneShot.setSingleShot(true);
        oneShot.onTimeout([&timerTicks] { ++timerTicks; });
        oneShot.start(25);
        NT_VERIFY(nt::waitFor([&] { return timerTicks == 1; }, 2000));

        int repeatTicks = 0;
        muzaiten::native::NativeTimer repeating(loop);
        repeating.setSingleShot(false);
        repeating.onTimeout([&] {
            ++repeatTicks;
            if (repeatTicks >= 3) {
                repeating.stop();
            }
        });
        repeating.start(15);
        NT_VERIFY(nt::waitFor([&] { return repeatTicks >= 3; }, 2000));

        int fds[2] = {-1, -1};
        NT_COMPARE(::pipe(fds), 0);
        bool fdReadable = false;
        char received = 0;
        NT_VERIFY(loop.addFd(fds[0], EPOLLIN, [&](std::uint32_t) {
            if (::read(fds[0], &received, 1) == 1) {
                fdReadable = true;
            }
        }));
        const char payload = 'Z';
        NT_COMPARE(::write(fds[1], &payload, 1), ssize_t{1});
        NT_VERIFY(nt::waitFor([&] { return fdReadable; }, 2000));
        NT_COMPARE(received, 'Z');
        NT_VERIFY(loop.removeFd(fds[0]));
        ::close(fds[0]);
        ::close(fds[1]);
    }

    void persistSettingDoesNotRevertWhenUnrelatedDebouncedWriteFollows()
    {
        nt::TempDir temp("settings-mirror-");
        NT_VERIFY(temp.isValid());
        const auto dbPath = temp.filePath("state.sqlite");

        SettingsStore store(dbPath.string());
        NT_VERIFY(store.isOpen());
        const auto mirror = store.mirror();
        NT_VERIFY(mirror != nullptr);

        // Stage k=v1 in pending (debounced), then persistSetting(k, v2), then bump
        // global revision with an unrelated debounced edit setSetting(other, x).
        NT_VERIFY(mirror->setSetting("threshold", "v1"));

        bool persistDone = false;
        bool persistOk = false;
        mirror->persistSetting("threshold", "v2", {},
                               [&](bool ok, const std::string &) {
                                   persistDone = true;
                                   persistOk = ok;
                               });

        NT_VERIFY(mirror->setSetting("unrelated", "x"));

        NT_VERIFY(nt::waitFor([&] { return persistDone; }, 5000));
        NT_VERIFY(persistOk);
        NT_COMPARE(mirror->setting("threshold"), std::string("v2"));

        // Flush the debounced pending map: stale v1 must NOT revert threshold on disk.
        NT_VERIFY(flushMirror(mirror));
        NT_COMPARE(mirror->setting("threshold"), std::string("v2"));
        NT_COMPARE(mirror->setting("unrelated"), std::string("x"));
        NT_COMPARE(readSettingFromSqlite(dbPath, "threshold"), std::string("v2"));
        NT_COMPARE(readSettingFromSqlite(dbPath, "unrelated"), std::string("x"));

        stopMirror(mirror);
    }

    void newerSetSettingWinsOverInFlightPersistSetting()
    {
        nt::TempDir temp("settings-mirror-");
        NT_VERIFY(temp.isValid());
        const auto dbPath = temp.filePath("state.sqlite");

        SettingsStore store(dbPath.string());
        NT_VERIFY(store.isOpen());
        const auto mirror = store.mirror();
        NT_VERIFY(mirror != nullptr);

        bool persistDone = false;
        bool persistOk = false;
        mirror->persistSetting("threshold", "v2", {},
                               [&](bool ok, const std::string &) {
                                   persistDone = true;
                                   persistOk = ok;
                               });

        // Immediately issue a newer setSetting on the same key while persistSetting is in flight.
        NT_VERIFY(mirror->setSetting("threshold", "v3"));

        NT_VERIFY(nt::waitFor([&] { return persistDone; }, 5000));
        NT_VERIFY(persistOk);
        // In-memory state must keep newer v3, never clobbered back to v2.
        NT_COMPARE(mirror->setting("threshold"), std::string("v3"));

        NT_VERIFY(flushMirror(mirror));
        NT_COMPARE(mirror->setting("threshold"), std::string("v3"));
        NT_COMPARE(readSettingFromSqlite(dbPath, "threshold"), std::string("v3"));

        stopMirror(mirror);
    }
};

NT_MAIN(SettingsMirrorTest)
