#include "domain/HistoryStore.h"

#include "app/StorePathChecks.h"
#include "domain/LegacyPreparation.h"
#include "musicdata/Cbor.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"

#include <QFile>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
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

std::pair<fs::path, fs::path> checkedProfileData(const AppPaths::Profile &profile)
{
    if (profile.root.isEmpty()) {
        const auto data = StorePaths::ordinaryDataRoot(profile);
        return {data, data};
    }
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
    return {root, data};
}
CoreResult<fs::path> generationPointerFile(const AppPaths::Profile &profile, const char *name,
    const QString &aliasMessage)
{
    try {
        const auto [root, data] = checkedProfileData(profile);
        const auto generations = data / "generations";
        checkedDirectory(displayPath(generations), data);
        checkPrivateDirectories(root, generations);
        const auto file = generations / name;
        const auto text = displayPath(file);
        const auto resolved = StorePaths::contained(text, data);
        if (StorePaths::absolute(text) != resolved)
            throw StorePaths::Refusal(text, aliasMessage);
        return file;
    } catch (const StorePaths::Refusal &error) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, error.what()});
    }
}

CoreResult<SelectedGenerationRecord> readGenerationPointer(const AppPaths::Profile &profile, const char *name,
    const QString &aliasMessage, const char *missingMessage, const char *label)
{
    const auto path = generationPointerFile(profile, name, aliasMessage);
    if (!path) return std::unexpected(path.error());
    const int fd = ::open(path->c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT)
            return std::unexpected(CoreError{CoreErrorCode::Unopened, missingMessage});
        return std::unexpected(CoreError{errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            std::string("Cannot open ") + label});
    }
    struct Guard {
        int descriptor;
        ~Guard() { ::close(descriptor); }
    } guard{fd};

    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || info.st_nlink != 1 || (info.st_mode & 077) || info.st_size <= 0 || info.st_size > 4096)
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, std::string("Invalid ") + label});

    musicdata::Bytes raw(static_cast<std::size_t>(info.st_size));
    for (std::size_t offset = 0; offset < raw.size();) {
        const auto count = ::read(fd, raw.data() + offset, raw.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0)
            return std::unexpected(CoreError{CoreErrorCode::Storage, std::string("Cannot read ") + label});
        offset += static_cast<std::size_t>(count);
    }

    try {
        using namespace musicdata;
        const auto saved = decodeRecord(raw, 4096);
        const auto *entries = std::get_if<Value::Map>(&saved.data);
        if (!entries)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Malformed ") + label});
        const auto findMember = [&](std::string_view key) -> const Value * {
            for (const auto &[k, v] : *entries) {
                if (const auto *entryName = std::get_if<std::string>(&k.data); entryName && *entryName == key)
                    return &v;
            }
            return nullptr;
        };
        const auto textOf = [&](std::string_view key) -> std::string_view {
            if (const auto *val = findMember(key)) {
                if (const auto *s = std::get_if<std::string>(&val->data)) return *s;
            }
            return {};
        };
        const auto *versionVal = findMember("version");
        const auto *version = versionVal ? std::get_if<std::uint64_t>(&versionVal->data) : nullptr;
        const auto genText = textOf("generation");
        const auto operation = textOf("operation");
        const auto priorText = textOf("prior_generation");
        if (!version || *version != 1)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Unsupported ") + label});
        const auto generation = GenerationId::parse(genText);
        if (!generation) return std::unexpected(generation.error());
        if (!priorText.empty() && !GenerationId::parse(priorText))
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Invalid prior generation in selection pointer"});
        if (operation.size() > 128)
            return std::unexpected(CoreError{CoreErrorCode::Rejected, "Invalid operation ID in selection pointer"});

        Value::Map expectedEntries;
        expectedEntries.emplace_back(Value{std::string("version")}, Value{std::uint64_t(1)});
        expectedEntries.emplace_back(Value{std::string("generation")}, Value{generation->text()});
        if (!operation.empty())
            expectedEntries.emplace_back(Value{std::string("operation")}, Value{std::string(operation)});
        if (!priorText.empty())
            expectedEntries.emplace_back(Value{std::string("prior_generation")}, Value{std::string(priorText)});
        if (!std::ranges::equal(encodeRecord(Value{std::move(expectedEntries)}), raw))
            return std::unexpected(CoreError{CoreErrorCode::Rejected, std::string("Non-canonical ") + label});

        return SelectedGenerationRecord{*generation, std::string(operation), std::string(priorText)};
    } catch (const musicdata::CodecError &error) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, error.what()});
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
        const auto [root, data] = checkedProfileData(profile);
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

CoreResult<fs::path> HistoryPath::selectedFile(const AppPaths::Profile &profile)
{
    return generationPointerFile(profile, "selected.cbor",
        QStringLiteral("Selected generation pointer uses an alias"));
}

CoreResult<SelectedGenerationRecord> HistoryPath::readSelectedGeneration(const AppPaths::Profile &profile)
{
    return readGenerationPointer(profile, "selected.cbor",
        QStringLiteral("Selected generation pointer uses an alias"),
        "No selected store generation is configured",
        "selected store generation pointer");
}

CoreResult<SelectedGenerationRecord> HistoryPath::readLegacyRollback(const AppPaths::Profile &profile)
{
    return readGenerationPointer(profile, legacyRollbackName,
        QStringLiteral("Legacy rollback receipt uses an alias"),
        "No legacy rollback receipt is configured",
        "legacy rollback receipt");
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
