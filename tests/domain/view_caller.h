#pragma once

#include <string_view>

void installViewBenchmark();

namespace muzaiten::domain {
class CoreStore;
}

void runViewFixture(muzaiten::domain::CoreStore &store, std::string_view operation);
