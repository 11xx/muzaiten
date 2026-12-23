#pragma once

#include "domain/HistoryStore.h"
#include "native/JsonFwd.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace RadioHistory {
using muzaiten::domain::CoreResult;
using muzaiten::domain::HistoryStore;

struct Play {
    std::string path, file, recording, outcome, source;
    std::int64_t started = 0, playedMs = 0, durationMs = 0;
};

CoreResult<void> visitRuntime(const HistoryStore &history, std::string_view kind,
    const std::function<void(const muzaiten::native::Json &)> &visit);
CoreResult<void> visitPlays(const HistoryStore &history, const std::function<void(const Play &)> &visit);
} // namespace RadioHistory
