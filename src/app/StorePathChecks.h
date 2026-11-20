#pragma once

#include "app/AppPaths.h"

#include <filesystem>
#include <stdexcept>

namespace StorePaths {

class Refusal final : public std::runtime_error {
public:
    Refusal(QString path, QString message);
    const QString path;
};

std::filesystem::path absolute(const QString &path);
std::filesystem::path resolvedPath(const QString &path);
bool within(const std::filesystem::path &path, const std::filesystem::path &root);
std::filesystem::path isolatedRoot(const AppPaths::Profile &profile);
std::filesystem::path contained(const QString &path, const std::filesystem::path &root);
void checkDatabase(const QString &path, const std::filesystem::path &root, bool noAliases = false);

}
