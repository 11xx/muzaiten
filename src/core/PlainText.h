#pragma once

#include <string>
#include <string_view>

namespace PlainText {
// Editor plain text uses spaces for no-break spaces and LF for paragraph separators.
std::string normalize(std::string_view text);
}
