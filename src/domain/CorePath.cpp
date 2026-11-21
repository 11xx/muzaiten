#include "domain/HistoryStore.h"

#include "app/StorePathChecks.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"

#include <QFile>

#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {
namespace fs = std::filesystem;
using musicdata::TypeId;

QString displayPath(const fs::path &path)
{
    return QFile::decodeName(path.c_str());
}

fs::path checkedDirectory(const QString &name, const fs::path &root)
{
    const auto path = StorePaths::contained(name, root);
    if (name.isEmpty() || StorePaths::absolute(name) != path || displayPath(path) != name)
        throw StorePaths::Refusal(name, QStringLiteral("Core directory must use its canonical path"));
    return path;
}

void checkPrivateDirectories(const fs::path &root, const fs::path &directory)
{
    for (auto path = directory;; path = path.parent_path()) {
        struct stat info {};
        const int result = ::lstat(path.c_str(), &info);
        if ((result == 0 && (!S_ISDIR(info.st_mode) || info.st_uid != geteuid()
                                || (info.st_mode & (S_IWGRP | S_IWOTH))))
            || (result != 0 && errno != ENOENT)) {
            throw StorePaths::Refusal(displayPath(path), QStringLiteral("Core directory is not private"));
        }
        if (path == root)
            return;
    }
}
}

GenerationId GenerationId::mint()
{
    return GenerationId(TypeId::mint("localgen").format());
}

CoreResult<GenerationId> GenerationId::parse(std::string_view value)
{
    try {
        const auto decoded = TypeId::parse(value);
        if (decoded.prefix == "localgen" && decoded.uuid[6] >> 4 == 7
            && decoded.uuid[8] >> 6 == 2 && decoded.format() == value)
            return GenerationId(std::string(value));
    } catch (const musicdata::CodecError &) {
    }
    return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid local generation ID"});
}

CoreResult<CorePath> CorePath::checked(const AppPaths::Profile &profile, const GenerationId &generation,
    const QString &explicitFile)
{
    if (const auto valid = GenerationId::parse(generation.text()); !valid)
        return std::unexpected(valid.error());
    try {
        const auto root = StorePaths::isolatedRoot(profile);
        checkedDirectory(profile.root, root);
        const auto data = checkedDirectory(profile.data, root);
        if (data == root)
            throw StorePaths::Refusal(profile.data, QStringLiteral("Core data must be below the isolated root"));
        for (const auto &category : {profile.state, profile.cache, profile.config}) {
            const auto sibling = checkedDirectory(category, root);
            if (StorePaths::within(data, sibling) || StorePaths::within(sibling, data))
                throw StorePaths::Refusal(category, QStringLiteral("Core data overlaps another profile category"));
            checkPrivateDirectories(root, sibling);
        }
        const auto directory = data / "generations" / generation.text();
        checkedDirectory(displayPath(directory), data);
        checkPrivateDirectories(root, directory);
        const auto file = directory / "core.sqlite";
        if (!explicitFile.isEmpty() && explicitFile != displayPath(file))
            throw StorePaths::Refusal(explicitFile, QStringLiteral("Explicit Core path differs from the selected generation"));
        StorePaths::checkDatabase(displayPath(file), data, true);
        return CorePath(profile, generation, file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<HistoryPath> HistoryPath::checked(const AppPaths::Profile &profile, const GenerationId &generation,
    const QString &explicitFile)
{
    auto core = CorePath::checked(profile, generation);
    if (!core) return std::unexpected(core.error());
    const auto file = core->file.parent_path() / "history.sqlite";
    if (!explicitFile.isEmpty() && explicitFile != displayPath(file))
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Explicit History path differs from the selected generation"});
    try {
        StorePaths::checkDatabase(displayPath(file), StorePaths::absolute(profile.data), true);
        for (const auto &database : {core->file, file}) {
            for (const auto *suffix : {"", "-wal", "-shm", "-journal", ".lock"})
                StorePaths::privateFile(database.native() + suffix);
        }
        return HistoryPath(std::move(*core), file);
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

bool HistoryPath::storesExist() const
{
    return StorePaths::privateFile(core.file).has_value() && StorePaths::privateFile(file).has_value();
}

}
