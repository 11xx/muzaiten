// Queue-state save benchmark (dev tool; built by default, deliberately NOT
// registered with CTest). Timings are a product-decision artifact, not a gate.
//
// Builds a queue of N synthetic tracks inside a throwaway state root, saves it
// once, then moves the cursor M times with a save after each move. Reports the
// accepted structural save, the total and mean cost of accepted cursor saves, and the size of
// the persisted documents. Never touches the default XDG paths and never starts
// playback.
//
//   bench_queue_state [tracks=5000] [moves=100]

#include "NativeTestSupport.h"
#include "core/Track.h"
#include "db/SettingsStore.h"
#include "native/EventLoop.h"
#include "runtime/QueueSession.h"

#include <any>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#define private public
#include "app/AppCore.h"
#include "player/PlayerCore.h"
#undef private

#include "NativeRuntimeFixture.h"

namespace {

std::vector<Track> syntheticQueue(int count)
{
    std::vector<Track> tracks;
    tracks.reserve(static_cast<std::size_t>(count));
    char numBuf[16];
    for (int i = 0; i < count; ++i) {
        std::snprintf(numBuf, sizeof(numBuf), "%02d", i % 12 + 1);
        const std::string albumDir = "/bench/queue/album-" + std::to_string(i / 12);
        const std::string file = std::string(numBuf) + " - track.flac";
        Track track;
        track.path = albumDir + "/" + file;
        track.parentDir = albumDir;
        track.filename = file;
        track.title = "Synthetic track " + std::to_string(i);
        track.artistName = "Artist " + std::to_string(i % 97);
        track.albumArtistName = track.artistName;
        track.albumTitle = "Album " + std::to_string(i / 12);
        track.date = "2001";
        track.originalDate = track.date;
        track.trackNumber = i % 12 + 1;
        track.discNumber = 1;
        track.durationMs = 200'000 + (i % 60) * 1000;
        track.fileSize = 30'000'000 + i;
        track.codec = "flac";
        track.sampleRateHz = 44'100;
        track.bitrateKbps = 900;
        track.channels = 2;
        track.bitDepth = 16;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

int positiveArg(int argc, char **argv, int position, int fallback)
{
    if (argc <= position) {
        return fallback;
    }
    const int value = std::atoi(argv[position]);
    return value > 0 ? value : fallback;
}

} // namespace

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);

    nt::TempDir stateRoot("bench-queue-state-");
    if (!stateRoot.isValid()) {
        std::fprintf(stderr, "cannot create a temporary state root\n");
        return 1;
    }
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", stateRoot.pathString());
    nt::ScopedEnv silentEnv("MUZAITEN_DEMO_SILENT_AUDIO", "1");

    const int trackCount = positiveArg(argc, argv, 1, 5000);
    const int moves = positiveArg(argc, argv, 2, 100);

    nt::RuntimeFixture runtime;
    if (!runtime.start()) {
        std::fprintf(stderr, "runtime startup failed: %s\n", runtime.startupError().c_str());
        return 1;
    }
    AppCore &core = runtime.core();
    PlayerCore *player = core.player();
    player->resetQueue(syntheticQueue(trackCount), 0);

    auto start = std::chrono::steady_clock::now();
    core.queueSession()->saveQueueState();
    const auto structuralUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();

    start = std::chrono::steady_clock::now();
    for (int step = 1; step <= moves; ++step) {
        const int index = step % trackCount;
        player->m_queueIndex = index;
        player->m_playNextInsertIndex = index + 1;
        core.queueSession()->saveQueueState();
    }
    const auto cursorUs = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count();

    const std::size_t stateBytes = core.settings()->setting("queue.state").size();
    const std::size_t cursorBytes = core.settings()->setting("queue.cursor").size();

    std::printf("tracks=%d moves=%d\n", trackCount, moves);
    std::printf("settings=accepted_edits durability_flush=excluded_from_timing\n");
    std::printf("structural save: %.3f ms\n", static_cast<double>(structuralUs) / 1000.0);
    std::printf("cursor saves: total %.3f ms, mean %.3f ms\n",
                static_cast<double>(cursorUs) / 1000.0,
                static_cast<double>(cursorUs) / 1000.0 / moves);
    std::printf("queue.state: %lld bytes\n", static_cast<long long>(stateBytes));
    std::printf("queue.cursor: %lld bytes\n", static_cast<long long>(cursorBytes));
    if (!runtime.shutdown()) {
        std::fprintf(stderr, "runtime shutdown failed\n");
        return 1;
    }
    return 0;
}
