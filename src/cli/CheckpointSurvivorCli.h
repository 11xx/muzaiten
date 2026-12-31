#pragma once

#include <filesystem>
#include <string>
#include <vector>

int runCheckpointSurvivor(const std::vector<std::string> &args, const std::filesystem::path &checkpointDir, bool json);
