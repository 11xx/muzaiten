#pragma once

#include <string>
#include <vector>

// Writes every listen as one line of JSON, in the shape ListenBrainz uses.
int runListensExport(std::vector<std::string> arguments, bool json);
