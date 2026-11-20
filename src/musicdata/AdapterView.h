#pragma once

#include "AdapterStore.h"

#include <iosfwd>

namespace muzaiten::musicdata {

void queryAdapterView(const std::filesystem::path &state, const Value &request, std::ostream &output,
    const AdapterOptions &options);

}
