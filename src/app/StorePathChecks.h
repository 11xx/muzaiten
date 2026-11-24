#pragma once

#include "app/AppPaths.h"

#include <filesystem>
#include <stdexcept>
#include <optional>
#include <sys/stat.h>

namespace StorePaths {

class Refusal final : public std::runtime_error {
public:
    Refusal(QString path, QString message);
    const QString path;
};

std::filesystem::path absolute(const QString &path);
std::filesystem::path resolvedPath(const QString &path);
bool within(const std::filesystem::path &path, const std::filesystem::path &root);
std::filesystem::path ordinaryDataRoot(const AppPaths::Profile &profile);
std::filesystem::path isolatedRoot(const AppPaths::Profile &profile);
std::filesystem::path contained(const QString &path, const std::filesystem::path &root);
std::optional<struct stat> privateFile(const std::filesystem::path &path);
void checkDatabase(const QString &path, const std::filesystem::path &root, bool noAliases = false);

}
