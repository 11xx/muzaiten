#pragma once

#include "app/StoreFile.h"

#include <QString>

#include <string>

class StoreFixtureFile {
public:
    static StoreFile at(const QString &path) { return StoreFile(path.toStdString()); }
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};
