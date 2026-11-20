#pragma once

#include "domain/CoreSql.h"

namespace muzaiten::domain::detail {

void refreshHistoryCounts(const Database &history, std::uint64_t sequence,
    const std::function<bool()> &cancelled, const std::function<CoreStore()> &openCore);

}
