#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/StorageProbe.h"
#include "native/EventLoop.h"
#include "playback/SourceOpenCheck.h"

#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>

namespace {

// Holds every open and stat of a file named "asleep" until the disk wakes.
struct Disk {
    std::mutex mutex;
    std::condition_variable changed;
    bool awake = true;
    int waiting = 0;

    void access(const char *path)
    {
        if (!path || !std::strstr(path, "asleep")) return;
        std::unique_lock lock(mutex);
        ++waiting;
        changed.notify_all();
        changed.wait(lock, [&] { return awake; });
        --waiting;
        changed.notify_all();
    }
    void sleep() { std::scoped_lock lock(mutex); awake = false; }
    void wake()
    {
        std::unique_lock lock(mutex);
        awake = true;
        changed.notify_all();
        changed.wait(lock, [&] { return waiting == 0; });
    }
};

Disk &disk()
{
    static auto *value = new Disk;
    return *value;
}

template <typename Function>
Function next(const char *name) { return reinterpret_cast<Function>(::dlsym(RTLD_NEXT, name)); }

using Clock = std::chrono::steady_clock;

std::string song(const std::filesystem::path &folder)
{
    const auto path = folder / "asleep.flac";
    return nt::writeFile(path, "invented") ? path.string() : std::string{};
}

} // namespace

extern "C" int open(const char *path, int flags, ...)
{
    static const auto real = next<int (*)(const char *, int, ...)>("open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, mode_t);
        va_end(args);
    }
    disk().access(path);
    return real(path, flags, mode);
}

extern "C" int stat(const char *path, struct stat *out)
{
    static const auto real = next<int (*)(const char *, struct stat *)>("stat");
    disk().access(path);
    return real(path, out);
}

class SourceOpenCheckTest final {
public:
    NT_SUITE(SourceOpenCheckTest)
        NT_CASE(storageThatAnswersNeedsNoWait)
        NT_CASE(sleepingStorageReportsLater)
        NT_CASE(droppedCheckStaysSilent)
        NT_CASE(resolverGivesUpOnSleepingStorage)
    NT_END_SUITE()

private:
    void storageThatAnswersNeedsNoWait();
    void sleepingStorageReportsLater();
    void droppedCheckStaysSilent();
    void resolverGivesUpOnSleepingStorage();
};

void SourceOpenCheckTest::storageThatAnswersNeedsNoWait()
{
    nt::TempDir folder;
    muzaiten::native::EventLoop loop;
    int ready = 0;
    SourceOpenCheck check(loop, [&] { ++ready; });
    NT_VERIFY(check.start(song(folder.path())));
    NT_VERIFY(!check.pending());
    NT_VERIFY(check.start((std::filesystem::path(folder.path()) / "missing.flac").string()));
    loop.runOnce(0);
    NT_COMPARE(ready, 0);
}

void SourceOpenCheckTest::sleepingStorageReportsLater()
{
    nt::TempDir folder;
    const auto path = song(folder.path());
    muzaiten::native::EventLoop loop;
    int ready = 0;
    SourceOpenCheck check(loop, [&] { ++ready; });
    disk().sleep();
    const auto began = Clock::now();
    const bool now = check.start(path);
    const auto took = Clock::now() - began;
    const bool pending = check.pending();
    disk().wake();
    NT_VERIFY(!now);
    NT_VERIFY(pending);
    NT_VERIFY(took < std::chrono::milliseconds(500));
    for (int i = 0; i < 100 && ready == 0; ++i) loop.runOnce(20);
    NT_COMPARE(ready, 1);
    NT_VERIFY(!check.pending());
}

void SourceOpenCheckTest::droppedCheckStaysSilent()
{
    nt::TempDir folder;
    const auto path = song(folder.path());
    muzaiten::native::EventLoop loop;
    int ready = 0;
    SourceOpenCheck check(loop, [&] { ++ready; });
    disk().sleep();
    NT_VERIFY(!check.start(path));
    // Its report may already be in the loop when the check is dropped.
    disk().wake();
    check.cancel();
    NT_VERIFY(!check.pending());
    for (int i = 0; i < 10; ++i) loop.runOnce(10);
    NT_COMPARE(ready, 0);
}

void SourceOpenCheckTest::resolverGivesUpOnSleepingStorage()
{
    nt::TempDir folder;
    const auto path = song(folder.path());
    StorageProbe probe;
    const auto known = probe.resolve(PathResolver{}, path, PathUse::Read);
    NT_VERIFY(known.has_value());
    NT_COMPARE(known->preferredPath, path);
    const auto missing = probe.resolve(PathResolver{}, path + ".gone", PathUse::Read);
    NT_VERIFY(missing.has_value());
    NT_VERIFY(missing->preferredPath.empty());

    disk().sleep();
    const auto began = Clock::now();
    bool unanswered = true;
    for (int i = 0; i < 200; ++i)
        unanswered = unanswered && !probe.resolve(PathResolver{}, path, PathUse::Read);
    const auto took = Clock::now() - began;
    disk().wake();
    NT_VERIFY(unanswered);
    // One question waited. The other 199 did not.
    NT_VERIFY(took < std::chrono::milliseconds(500));
    std::optional<PathResolution> again;
    for (int i = 0; i < 100 && !again; ++i) again = probe.resolve(PathResolver{}, path, PathUse::Read);
    NT_VERIFY(again.has_value());
    NT_COMPARE(again->preferredPath, path);
}

NT_MAIN(SourceOpenCheckTest)
