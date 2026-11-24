#pragma once

#include "domain/PortableCommands.h"

namespace muzaiten::domain {
class PairedRead;
namespace detail {
void exportPortable(const PairedRead &read, const ExportPortable &command, const std::function<bool()> &stop);
}
}
