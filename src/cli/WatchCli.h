#pragma once

#include "native/JsonFwd.h"

#include <string>
#include <vector>

// The one-line summary that `status` and `watch` share.
std::string statusHeadline(const muzaiten::native::Json &status);

// Follow the player and print one line for each change until it closes.
int runWatch(std::vector<std::string> arguments, bool json);
