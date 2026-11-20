#pragma once

#include "app/StoreFile.h"

class StoreFixtureFile {
public:
    static StoreFile at(QString path) { return StoreFile(std::move(path)); }
};
