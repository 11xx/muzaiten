#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/StorageProbe.h"
#include "playback/GStreamerInit.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// Holds every open, stat and read of a file named "asleep" until the disk wakes.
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

// The file under test. One is open at a time.
std::atomic<int> sleepyFd{-1};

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
    const int fd = real(path, flags, mode);
    if (fd >= 0 && path && std::strstr(path, "asleep")) sleepyFd = fd;
    return fd;
}

extern "C" int stat(const char *path, struct stat *out)
{
    static const auto real = next<int (*)(const char *, struct stat *)>("stat");
    disk().access(path);
    return real(path, out);
}

extern "C" ssize_t pread(int fd, void *out, size_t size, off_t offset)
{
    static const auto real = next<ssize_t (*)(int, void *, size_t, off_t)>("pread");
    if (fd == sleepyFd) disk().access("asleep");
    return real(fd, out, size, offset);
}

namespace {

struct Pipeline {
    GstElement *pipeline = gst_pipeline_new(nullptr);
    GstElement *source = nullptr;
    GstElement *sink = gst_element_factory_make("appsink", nullptr);

    explicit Pipeline(const std::string &path)
    {
        gchar *uri = gst_filename_to_uri(path.c_str(), nullptr);
        source = gst_element_make_from_uri(GST_URI_SRC, uri, nullptr, nullptr);
        g_free(uri);
        g_object_set(sink, "sync", FALSE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline), source, sink, nullptr);
        gst_element_link(source, sink);
    }
    ~Pipeline()
    {
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
    }

    std::string factory() const { return GST_OBJECT_NAME(gst_element_get_factory(source)); }

    std::string rest()
    {
        std::string bytes;
        while (GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 5 * GST_SECOND)) {
            GstMapInfo map;
            gst_buffer_map(gst_sample_get_buffer(sample), &map, GST_MAP_READ);
            bytes.append(reinterpret_cast<const char *>(map.data), map.size);
            gst_buffer_unmap(gst_sample_get_buffer(sample), &map);
            gst_sample_unref(sample);
        }
        return bytes;
    }

    bool failed()
    {
        GstBus *bus = gst_element_get_bus(pipeline);
        GstMessage *message = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GST_MESSAGE_ERROR);
        gst_object_unref(bus);
        if (!message) return false;
        gst_message_unref(message);
        return true;
    }
};

template <typename Function>
std::chrono::milliseconds timed(Function &&function)
{
    const auto began = Clock::now();
    function();
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began);
}

constexpr std::chrono::milliseconds kAtOnce{500};

// A busy machine can miss the short wait, so ask until there is an answer.
std::optional<PathResolution> ask(StorageProbe &probe, const std::string &path)
{
    std::optional<PathResolution> answer;
    for (int i = 0; i < 1000 && !answer; ++i) {
        answer = probe.resolve(PathResolver{}, path, PathUse::Read);
        if (!answer) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return answer;
}

} // namespace

class SlowStorageTest final {
public:
    NT_SUITE(SlowStorageTest)
        NT_CASE(sourceDeliversTheWholeFile)
        NT_CASE(sourceReportsMissingFiles)
        NT_CASE(sleepingOpenHoldsNoStateChange)
        NT_CASE(sleepingReadHoldsNoStateChange)
        NT_CASE(resolverGivesUpOnSleepingStorage)
    NT_END_SUITE()

private:
    void sourceDeliversTheWholeFile();
    void sourceReportsMissingFiles();
    void sleepingOpenHoldsNoStateChange();
    void sleepingReadHoldsNoStateChange();
    void resolverGivesUpOnSleepingStorage();
};

void SlowStorageTest::sourceDeliversTheWholeFile()
{
    GStreamerInit::ensureInitialized();
    nt::TempDir folder;
    // Longer than the reads held in memory, with an odd end.
    std::string bytes(1536 * 1024 + 7, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<char>((i * 2654435761U) >> 24);
    const auto path = folder.path() / "whole #1 \xc3\xa9.flac";
    NT_VERIFY(nt::writeFile(path, bytes));
    Pipeline pipeline(path.string());
    NT_COMPARE(pipeline.factory(), std::string("mztfilesrc"));
    gst_element_set_state(pipeline.pipeline, GST_STATE_PLAYING);
    NT_VERIFY(pipeline.rest() == bytes);

    gint64 length = 0;
    NT_VERIFY(gst_element_query_duration(pipeline.source, GST_FORMAT_BYTES, &length));
    NT_COMPARE(length, static_cast<gint64>(bytes.size()));
    // A claim to know the playing time would keep a decoder from giving its own.
    NT_VERIFY(!gst_element_query_duration(pipeline.source, GST_FORMAT_TIME, &length));

    for (const std::int64_t offset : {std::int64_t{0}, std::int64_t{262143}, std::int64_t{1000001}}) {
        NT_VERIFY(gst_element_seek_simple(pipeline.pipeline, GST_FORMAT_BYTES, GST_SEEK_FLAG_FLUSH, offset));
        NT_VERIFY(pipeline.rest() == bytes.substr(static_cast<std::size_t>(offset)));
    }

    const auto empty = folder.path() / "empty.flac";
    NT_VERIFY(nt::writeFile(empty, std::string_view{}));
    Pipeline none(empty.string());
    gst_element_set_state(none.pipeline, GST_STATE_PLAYING);
    NT_VERIFY(none.rest().empty());
}

void SlowStorageTest::sourceReportsMissingFiles()
{
    GStreamerInit::ensureInitialized();
    nt::TempDir folder;
    Pipeline missing((folder.path() / "missing.flac").string());
    gst_element_set_state(missing.pipeline, GST_STATE_PLAYING);
    NT_VERIFY(missing.failed());
    Pipeline directory(folder.path().string());
    gst_element_set_state(directory.pipeline, GST_STATE_PLAYING);
    NT_VERIFY(directory.failed());
}

void SlowStorageTest::sleepingOpenHoldsNoStateChange()
{
    GStreamerInit::ensureInitialized();
    nt::TempDir folder;
    const auto path = song(folder.path());
    Pipeline pipeline(path);
    disk().sleep();
    const auto started = timed([&] { gst_element_set_state(pipeline.pipeline, GST_STATE_PLAYING); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto stopped = timed([&] { gst_element_set_state(pipeline.pipeline, GST_STATE_READY); });
    const auto again = timed([&] { gst_element_set_state(pipeline.pipeline, GST_STATE_PLAYING); });
    disk().wake();
    NT_VERIFY(started < kAtOnce);
    NT_VERIFY(stopped < kAtOnce);
    NT_VERIFY(again < kAtOnce);
    NT_COMPARE(pipeline.rest(), std::string("invented"));
}

void SlowStorageTest::sleepingReadHoldsNoStateChange()
{
    GStreamerInit::ensureInitialized();
    nt::TempDir folder;
    const auto path = song(folder.path());
    const std::string bytes(3 * 1024 * 1024, 'x');
    NT_VERIFY(nt::writeFile(path, bytes));
    Pipeline pipeline(path);
    g_object_set(pipeline.sink, "max-buffers", 1, nullptr);
    gst_element_set_state(pipeline.pipeline, GST_STATE_PLAYING);
    GstSample *first = gst_app_sink_try_pull_sample(GST_APP_SINK(pipeline.sink), 5 * GST_SECOND);
    NT_VERIFY(first != nullptr);
    gst_sample_unref(first);

    disk().sleep();
    const auto sought = timed([&] {
        gst_element_seek_simple(pipeline.pipeline, GST_FORMAT_BYTES, GST_SEEK_FLAG_FLUSH, 2 * 1024 * 1024);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const auto soughtAgain = timed([&] {
        gst_element_seek_simple(pipeline.pipeline, GST_FORMAT_BYTES, GST_SEEK_FLAG_FLUSH, 1024 * 1024);
    });
    const auto stopped = timed([&] { gst_element_set_state(pipeline.pipeline, GST_STATE_NULL); });
    disk().wake();
    NT_VERIFY(sought < kAtOnce);
    NT_VERIFY(soughtAgain < kAtOnce);
    NT_VERIFY(stopped < kAtOnce);
}

void SlowStorageTest::resolverGivesUpOnSleepingStorage()
{
    nt::TempDir folder;
    const auto path = song(folder.path());
    StorageProbe probe;
    const auto known = ask(probe, path);
    NT_VERIFY(known.has_value());
    NT_COMPARE(known->preferredPath, path);
    const auto missing = ask(probe, path + ".gone");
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
    const auto again = ask(probe, path);
    NT_VERIFY(again.has_value());
    NT_COMPARE(again->preferredPath, path);
}

NT_MAIN(SlowStorageTest)
