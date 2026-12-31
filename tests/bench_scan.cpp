// Native half of tools/scan-benchmark (dev tool; built by default, deliberately
// NOT registered with CTest). It creates the private profile the benchmark
// scans into, and measures the reads a scan cannot avoid, without a database.
//
//   bench_scan profile <new state root> <music directory> core|legacy
//   bench_scan stat <music directory> <threads>
//   bench_scan tags <music directory> <threads>
//
// Each command prints one JSON object.

#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "scanner/DirectoryWalker.h"
#include "scanner/TagReader.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/stat.h>

namespace {

namespace fs = std::filesystem;
using muzaiten::native::Json;
using Clock = std::chrono::steady_clock;

double millisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

int fail(const std::string &message)
{
    std::fprintf(stderr, "bench_scan: %s\n", message.c_str());
    return 1;
}

int print(const Json &value)
{
    std::printf("%s\n", muzaiten::native::dumpJson(value).c_str());
    return 0;
}

int createProfile(const std::string &root, const std::string &music, std::string_view storage)
{
    using namespace muzaiten::domain;
    if (fs::exists(root)) return fail("the state root already exists");
    for (const auto *name : {"", "data", "state", "cache", "config"}) {
        const auto directory = fs::path(root) / name;
        fs::create_directories(directory);
        fs::permissions(directory, fs::perms::owner_all);
    }
    {
        Database configuration("bench-scan-profile");
        if (!configuration.open((fs::path(root) / "data/library.sqlite").string()))
            return fail(configuration.lastError());
        ScanRoot source;
        source.name = "Benchmark";
        source.path = music;
        source.scanEnabled = true;
        source.libraryEnabled = true;
        if (!configuration.saveScanRoot(source)) return fail(configuration.lastError());
    }
    if (storage == "legacy") return print(Json{{"generation", "legacy"}});

    ::setenv("MUZAITEN_STATE_ROOT", root.c_str(), 1);
    const auto generation = GenerationId::mint();
    const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), generation);
    if (!pair) return fail(pair.error().detail);
    std::optional<CoreResult<void>> opened;
    DomainCoordinator owner(*pair, DomainOpen::InitializePair,
        [&](CoreResult<void> result) { opened = std::move(result); });
    if (!nt::waitFor([&] { return opened.has_value(); }, 30000)) return fail("Core did not open");
    if (!*opened) return fail(opened->error().detail);
    bool closed = false;
    owner.close([&] { closed = true; });
    if (!nt::waitFor([&] { return closed; }, 30000)) return fail("Core did not close");
    return print(Json{{"generation", generation.text()}});
}

int readFiles(const std::string &music, int threads, bool tags)
{
    const auto start = Clock::now();
    DirectoryWalker::ReadIssue issue;
    auto found = DirectoryWalker({threads, false, nullptr, &issue}).enumerate(music);
    const auto walked = millisecondsSince(start);
    if (issue.count != 0) return fail(issue.path + " could not be read");
    // Compare paths and signatures as well as time.
    std::ranges::sort(found, {}, &DirectoryWalker::Found::path);
    std::string listing;
    for (const auto &file : found) {
        listing += file.path.substr(music.size());
        listing += '\0' + std::to_string(file.observed.signature.size) + '\n';
    }
    Json result{{"threads", threads}, {"files", found.size()}, {"walk_ms", walked},
        {"listing", muzaiten::native::sha256Hex(listing)}};
    if (!tags) return print(result);

    std::atomic_size_t next = 0;
    std::atomic_int64_t readable = 0, archived = 0;
    const auto readStart = Clock::now();
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < threads; ++i) {
            workers.emplace_back([&] {
                const TagReader reader;
                for (std::size_t index; (index = next.fetch_add(1)) < found.size();) {
                    Track track;
                    MetadataBlob::FullMetadata metadata;
                    const auto &file = found[index];
                    if (!reader.readObserved(file.path, file.observed.signature, track, metadata)) continue;
                    ++readable;
                    archived += static_cast<std::int64_t>(MetadataBlob::encode(metadata).data.size());
                }
            });
        }
    }
    result["read_ms"] = millisecondsSince(readStart);
    result["readable"] = readable.load();
    result["archive_bytes"] = archived.load();
    return print(result);
}

} // namespace

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    const muzaiten::native::EventLoopScope scope(&loop);
    const std::string_view command = argc > 1 ? argv[1] : "";
    if (command == "profile" && argc == 5) {
        const std::string_view storage = argv[4];
        if (storage != "core" && storage != "legacy") return fail("choose core or legacy storage");
        return createProfile(argv[2], argv[3], storage);
    }
    if ((command == "stat" || command == "tags") && argc == 4) {
        int threads = 0;
        const std::string_view text = argv[3];
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), threads);
        if (error != std::errc{} || end != text.data() + text.size() || threads < 1 || threads > 256)
            return fail("threads must be a number from 1 to 256");
        return readFiles(fs::path(argv[2]).lexically_normal().string(), threads, command == "tags");
    }
    return fail("usage: profile ROOT MUSIC core|legacy, stat MUSIC THREADS or tags MUSIC THREADS");
}
