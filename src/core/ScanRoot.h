#pragma once

#include "core/ScanFile.h"

#include <string>

struct ScanRoot {
    int id = 0;
    std::string name;
    std::string path;
    bool scanEnabled = true;
    bool libraryEnabled = true;
    std::string createdAt;
    std::string updatedAt;
    std::string lastScannedAt;
    std::string lastError;
};
