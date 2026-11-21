#pragma once

#include "domain/HistoryStore.h"

#include <QJsonObject>

namespace RadioHistory {
using muzaiten::domain::CoreResult;
using muzaiten::domain::HistoryStore;

struct Play {
    QString path, file, recording, outcome, source;
    qint64 started, playedMs, durationMs;
};

CoreResult<void> visitRuntime(const HistoryStore &history, std::string_view kind,
    const std::function<void(const QJsonObject &)> &visit);
CoreResult<void> visitPlays(const HistoryStore &history, const std::function<void(const Play &)> &visit);
}
