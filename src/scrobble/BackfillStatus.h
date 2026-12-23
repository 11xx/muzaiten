#pragma once

#include <cstdint>
#include <string>

// Runtime-thread mirror of the backfill worker's state, refreshed from its
// progress/finished/failed signals and published to frontends and IPC.
struct BackfillStatus {
    std::string service;          // ListenHistoryStore::ListenBrainz/LastFm, empty when never run
    bool running = false;
    int processed = 0;
    int inserted = 0;             // rows stored by the current/most recent run
    int storedTotal = 0;          // cumulative imported rows in the DB (ListenBrainz)
    std::int64_t reachedTs = 0;   // ListenBrainz cursor reached; 0 for Last.fm/unknown
    std::int64_t totalListens = 0; // ListenBrainz listen-count total; 0 when unknown/Last.fm
    std::string lastMessage;      // outcome of the most recent finished/failed run
};
