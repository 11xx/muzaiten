#include "app/StoreGeneration.h"
#include "app/LegacySource.h"
#include "core/JsonQt.h"
#include "domain/HistoryStore.h"
#include "domain/LegacyPreparation.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"

#include <cerrno>
#include <cstdint>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <set>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {

constexpr auto libraryName = "library.sqlite";
constexpr auto playlistsName = "playlists.sqlite";
constexpr auto historyName = "history.sqlite";
constexpr auto settingsName = "state.sqlite";
constexpr auto featuresName = "features.sqlite";
constexpr auto artworkName = "artwork.sqlite";
constexpr auto selectedGenerationName = "selected.cbor";

QString child(const QString &dir, const char *name)
{
    if (dir.isEmpty()) return QString::fromLatin1(name);
    return dir.endsWith(QLatin1Char('/')) ? (dir + QString::fromLatin1(name))
        : (dir + QLatin1Char('/') + QString::fromLatin1(name));
}

QString joinPath(const QString &dir, const QString &leaf)
{
    if (dir.isEmpty()) return leaf;
    if (leaf.isEmpty()) return dir;
    if (leaf.startsWith(QLatin1Char('/'))) return leaf;
    return dir.endsWith(QLatin1Char('/')) ? (dir + leaf) : (dir + QLatin1Char('/') + leaf);
}

void validateContainedProfile(const AppPaths::Profile &profile, const std::filesystem::path &root,
                              const QStringList &explicitStorePaths)
{
    using namespace StorePaths;
    for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        contained(dir, root);
        std::error_code ec;
        const std::filesystem::path p(dir.toStdString());
        if (std::filesystem::exists(p, ec) && !std::filesystem::is_directory(p, ec)) {
            throw StoreGeneration::Refusal(dir, QStringLiteral("The isolated store directory is not a directory"));
        }
    }
    const QStringList profileStores{child(profile.data, libraryName), child(profile.data, playlistsName),
                          child(profile.data, historyName), child(profile.data, featuresName),
                          child(profile.state, settingsName), child(profile.state, "extensions.sqlite"),
                          child(profile.cache, artworkName), child(profile.cache, "semantic-query.sqlite")};
    for (const auto &db : profileStores + explicitStorePaths) {
        if (db.isEmpty()) continue;
        checkDatabase(db, root);
    }
    for (const auto &path : {child(profile.config, "muzaiten.conf"), child(profile.config, "radio-profiles.json"),
                             child(profile.config, "radio-taste-seeds.json"), child(profile.config, "radio-taste-seeds.json.lock"),
                             child(profile.config, "layouts"), child(profile.config, "skins"),
                             child(profile.data, "extensions-data"), child(profile.state, "extensions"),
                             child(profile.state, "umber"),
                             child(child(profile.state, "umber"), "workspace.state"),
                             child(child(profile.root, "data"), "extensions"),
                             child(child(profile.data, "generations"), "selected.cbor"),
                             child(child(profile.data, "generations"), ".selected.cbor.tmp"),
                             child(child(profile.data, "generations"), ".muzaiten-restore.owner"),
                             child(child(profile.data, "generations"), ".muzaiten-restore.owner.tmp"),
                             child(child(profile.data, "generations"), muzaiten::domain::legacyAdoptionName),
                             child(child(profile.data, "generations"), muzaiten::domain::legacyRollbackName),
                             child(profile.cache, "extensions"), child(profile.cache, "mpd-artwork"),
                             child(profile.cache, "artwork-files"), child(profile.cache, "umber"),
                             child(profile.cache, "search-index.cache"), child(profile.state, "muzaiten.lock")}) {
        contained(path, root);
    }
}

void validateDarkProfile(const AppPaths::Profile &profile, const QStringList &explicitStorePaths)
{
    using namespace StorePaths;
    const auto root = isolatedRoot(profile);
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &file : {child(ordinary.data, libraryName), child(ordinary.data, playlistsName),
                             child(ordinary.data, historyName), child(ordinary.state, settingsName)}) {
        if (within(resolvedPath(file), root)) {
            throw StoreGeneration::Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    validateContainedProfile(profile, root, explicitStorePaths);
}

bool entryPresent(const QString &path)
{
    struct stat info{};
    const std::string encoded = path.toStdString();
    if (::lstat(encoded.c_str(), &info) == 0) return true;
    if (errno == ENOENT) return false;
    throw StoreGeneration::Refusal(path, QStringLiteral("Cannot inspect the installation's library selection"));
}

std::uint64_t filesystemIdForPath(const QByteArray &native)
{
    struct statfs sfs{};
    if (::statfs(native.constData(), &sfs) != 0) return 0;
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
    const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
    return (hi << 32) | lo;
}

QByteArray stableVolumePrefix(const QByteArray &native, const struct stat &info)
{
    if (const auto fsid = filesystemIdForPath(native); fsid != 0) {
        return QByteArrayLiteral("fsid:") + QByteArray::number(qulonglong(fsid), 16).rightJustified(16, '0');
    }
    return QByteArray::number(qulonglong(info.st_dev));
}

bool parseLegacyDevIno(const QString &value, qulonglong &devOut, qulonglong &inoOut)
{
    const auto sep = value.indexOf(QLatin1Char(':'));
    if (sep <= 0 || sep + 1 >= value.size() || value.indexOf(QLatin1Char(':'), sep + 1) >= 0) return false;
    bool devOk = false;
    bool inoOk = false;
    const auto dev = value.left(sep).toULongLong(&devOk, 10);
    const auto ino = value.mid(sep + 1).toULongLong(&inoOk, 10);
    if (!devOk || !inoOk) return false;
    devOut = dev;
    inoOut = ino;
    return true;
}

struct MatchedDirectoryIdentity {
    bool matched = false;
    std::optional<qulonglong> legacyAnonymousDev;
    std::uint64_t fsid = 0;
};

MatchedDirectoryIdentity matchOwnedDirectoryIdentity(const QString &path, const QString &expected)
{
    const auto native = path.toUtf8();
    struct stat info{};
    if (::lstat(native.constData(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != ::geteuid() || (info.st_mode & 077))
        throw StoreGeneration::Refusal(path, QStringLiteral("The legacy generation directory is unavailable"));
    const auto fsid = filesystemIdForPath(native);
    const auto stable = QString::fromLatin1(stableVolumePrefix(native, info))
        + QLatin1Char(':') + QString::number(qulonglong(info.st_ino));
    if (expected == stable) return {true, std::nullopt, fsid};
    qulonglong expectedDev = 0;
    qulonglong expectedIno = 0;
    if (!parseLegacyDevIno(expected, expectedDev, expectedIno)) return {false, std::nullopt, fsid};
    if (expectedIno != qulonglong(info.st_ino)) return {false, std::nullopt, fsid};
    if (expectedDev == qulonglong(info.st_dev)) return {true, std::nullopt, fsid};
    // Anonymous filesystems (such as Btrfs subvolumes) allocate dynamic st_dev values
    // with major == 0 on each mount/reboot while keeping st_ino and f_fsid stable.
    if (major(static_cast<dev_t>(expectedDev)) == 0 && major(info.st_dev) == 0) {
        return {true, expectedDev, fsid};
    }
    return {false, std::nullopt, fsid};
}

std::optional<muzaiten::native::Json> readBridgeReceipt(const QString &path)
{
    const auto ref = [&path] { return StoreGeneration::Refusal(path, QStringLiteral("Invalid legacy adoption receipt")); };
    const std::string encoded = path.toStdString();
    const int fd = ::open(encoded.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) return std::nullopt;
    if (fd < 0) throw ref();
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } guard{fd};
    struct stat stamp{};
    if (::fstat(fd, &stamp) != 0 || !S_ISREG(stamp.st_mode) || stamp.st_uid != ::geteuid() ||
        stamp.st_nlink != 1 || (stamp.st_mode & 077) || stamp.st_size <= 0 || stamp.st_size > 1024 * 1024)
        throw ref();
    QByteArray data(static_cast<qsizetype>(stamp.st_size), Qt::Uninitialized);
    qsizetype offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::read(fd, data.data() + offset, static_cast<size_t>(data.size() - offset));
        if (n > 0) {
            offset += static_cast<qsizetype>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    data.resize(offset);
    auto report = muzaiten::jsonqt::parseJsonObject(data);
    if (!report || report->empty()) throw ref();
    return std::optional<muzaiten::native::Json>(std::in_place, std::move(*report));
}

AppPaths::Profile bridgeProfile(const AppPaths::Profile &profile, const QString &anchor)
{
    return StoreGeneration::bridgeRuntimeProfile(profile, anchor);
}

bool validOperationId(std::string_view operation)
{
    return !operation.empty() && operation.size() <= 128 &&
        operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") == std::string_view::npos;
}

QString computeLegacySourceIdentity(const AppPaths::Profile &profile)
{
    muzaiten::native::Sha256Hasher identity;
    const auto data = AppPaths::dataDir(profile, false);
    const auto state = AppPaths::stateDir(profile, false);
    for (const auto &path : {child(data, libraryName), child(data, playlistsName), child(data, historyName),
                            child(state, settingsName)}) {
        struct stat info{};
        const auto native = path.toUtf8();
        if (::lstat(native.constData(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
            info.st_nlink != 1)
            throw StoreGeneration::Refusal(path, QStringLiteral("The original legacy store cannot be verified"));
        identity.update(std::string_view(native.constData(), static_cast<size_t>(native.size())));
        identity.update(std::string_view("\0", 1));
        const QByteArray vol = stableVolumePrefix(native, info) + ':' + QByteArray::number(qulonglong(info.st_ino));
        identity.update(std::string_view(vol.constData(), static_cast<size_t>(vol.size())));
        identity.update(std::string_view("\0", 1));
    }
    return QString::fromStdString(identity.finalizeHex());
}

std::optional<QString> computeLegacySourceIdentityLegacy(const AppPaths::Profile &profile,
    std::optional<qulonglong> anonymousDevOverride, std::uint64_t requiredFsid)
{
    muzaiten::native::Sha256Hasher identity;
    const auto data = AppPaths::dataDir(profile, false);
    const auto state = AppPaths::stateDir(profile, false);
    for (const auto &path : {child(data, libraryName), child(data, playlistsName), child(data, historyName),
                            child(state, settingsName)}) {
        struct stat info{};
        const auto native = path.toUtf8();
        if (::lstat(native.constData(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
            info.st_nlink != 1)
            throw StoreGeneration::Refusal(path, QStringLiteral("The original legacy store cannot be verified"));
        qulonglong dev = qulonglong(info.st_dev);
        if (anonymousDevOverride.has_value()) {
            if (major(info.st_dev) != 0) return std::nullopt;
            if (requiredFsid != 0 && filesystemIdForPath(native) != requiredFsid) return std::nullopt;
            dev = *anonymousDevOverride;
        }
        identity.update(std::string_view(native.constData(), static_cast<size_t>(native.size())));
        identity.update(std::string_view("\0", 1));
        const QByteArray devIno = QByteArray::number(dev) + ':' + QByteArray::number(qulonglong(info.st_ino));
        identity.update(std::string_view(devIno.constData(), static_cast<size_t>(devIno.size())));
        identity.update(std::string_view("\0", 1));
    }
    return QString::fromStdString(identity.finalizeHex());
}

struct ValidatedAdoption {
    QString anchor;
    QString operation;
    bool deliveryContinuity = false;
    std::optional<qulonglong> legacyAnonymousDev;
    std::uint64_t fsid = 0;
};

ValidatedAdoption validateAdoptionReceipt(const AppPaths::Profile &profile, const QString &parent,
    const QString &adoptionPath, const muzaiten::native::Json &receipt, bool requireInstalled)
{
    using namespace muzaiten::domain;
    namespace jsonqt = muzaiten::jsonqt;
    const auto input = jsonqt::fieldObject(receipt, "input");
    const auto anchor = jsonqt::qstr(receipt, "generation");
    const auto operation = jsonqt::qstr(input, "operation");
    const auto *homeVal = jsonqt::findField(input, "home");
    if (jsonqt::qstr(receipt, "schema") != QStringLiteral("muzaiten-legacy-preparation/2") ||
        jsonqt::qstr(receipt, "prior_selector") != QStringLiteral("legacy") ||
        !homeVal || !homeVal->is_string() || jsonqt::qstrVal(*homeVal) != profile.installationPath() ||
        !GenerationId::parse(anchor.toStdString()) || !validOperationId(operation.toStdString()))
        throw StoreGeneration::Refusal(adoptionPath, QStringLiteral("The legacy adoption receipt does not belong to this installation"));
    std::optional<qulonglong> legacyAnonymousDev;
    std::uint64_t fsid = 0;
    if (requireInstalled) {
        const auto dirMatch = matchOwnedDirectoryIdentity(joinPath(parent, anchor),
            jsonqt::qstr(receipt, "generation_identity"));
        if (!dirMatch.matched)
            throw StoreGeneration::Refusal(adoptionPath, QStringLiteral("The legacy adoption receipt does not belong to this installation"));
        legacyAnonymousDev = dirMatch.legacyAnonymousDev;
        fsid = dirMatch.fsid;
        const auto expectedSource = jsonqt::qstr(input, "source_identity");
        bool sourceMatched = expectedSource == computeLegacySourceIdentity(profile);
        if (!sourceMatched) {
            const auto legacyCurrent = computeLegacySourceIdentityLegacy(profile, std::nullopt, 0);
            sourceMatched = legacyCurrent.has_value() && expectedSource == *legacyCurrent;
        }
        if (!sourceMatched && legacyAnonymousDev.has_value()) {
            const auto legacyReboot = computeLegacySourceIdentityLegacy(profile, legacyAnonymousDev, fsid);
            sourceMatched = legacyReboot.has_value() && expectedSource == *legacyReboot;
        }
        if (!sourceMatched)
            throw StoreGeneration::Refusal(adoptionPath, QStringLiteral("The selected library belongs to another legacy installation"));
    }
    return {anchor, operation, jsonqt::boolField(receipt, "delivery_continuity"), legacyAnonymousDev, fsid};
}

muzaiten::domain::ActivationSelectionReceipt validateSuccessorReceipt(const AppPaths::Profile &profile,
    const QString &parent, const QString &anchor, const QString &generation)
{
    namespace jsonqt = muzaiten::jsonqt;
    const auto directory = joinPath(parent, generation);
    const auto successorFile = child(directory, muzaiten::domain::legacySuccessorName);
    const auto successor = readBridgeReceipt(successorFile);
    const auto *homeVal = successor ? jsonqt::findField(*successor, "home") : nullptr;
    if (!successor || jsonqt::qstr(*successor, "schema") != QStringLiteral("muzaiten-legacy-successor/1") ||
        jsonqt::qstr(*successor, "anchor") != anchor || jsonqt::qstr(*successor, "generation") != generation ||
        !matchOwnedDirectoryIdentity(directory, jsonqt::qstr(*successor, "generation_identity")).matched ||
        !homeVal || !homeVal->is_string() || jsonqt::qstrVal(*homeVal) != profile.installationPath())
        throw StoreGeneration::Refusal(successorFile, QStringLiteral("This generation does not descend from the local legacy adoption"));
    const auto parsedGeneration = muzaiten::domain::GenerationId::parse(generation.toStdString());
    if (!parsedGeneration)
        throw StoreGeneration::Refusal(successorFile, QStringLiteral("This generation does not descend from the local legacy adoption"));
    const auto activation = muzaiten::domain::HistoryPath::readActivationSelectionReceipt(profile, *parsedGeneration);
    if (!activation ||
        activation->installedGeneration.text() != parsedGeneration->text() ||
        activation->priorGeneration.text() == parsedGeneration->text() ||
        activation->legacyAdoption != anchor.toStdString())
        throw StoreGeneration::Refusal(child(directory, "activation-receipt.cbor"),
            QStringLiteral("This generation does not descend from the local legacy adoption"));
    return *activation;
}

muzaiten::domain::ActivationSelectionReceipt validateLegacySuccessorChain(const AppPaths::Profile &profile,
    const QString &parent, const ValidatedAdoption &adoption, const QString &generation)
{
    using namespace muzaiten::domain;
    const auto anchorText = adoption.anchor.toStdString();
    const auto adoptionOp = adoption.operation.toStdString();
    std::set<std::string> visited;
    std::set<std::string> operations;
    std::string cursor = generation.toStdString();
    int hops = 0;
    bool requirePriorOperation = false;
    std::string expectedPriorOperation;
    std::optional<ActivationSelectionReceipt> head;
    for (;;) {
        if (cursor == anchorText) {
            if (hops == 0)
                throw StoreGeneration::Refusal(joinPath(parent, generation),
                    QStringLiteral("This generation does not descend from the local legacy adoption"));
            const auto anchorGen = GenerationId::parse(anchorText);
            if (!anchorGen)
                throw StoreGeneration::Refusal(joinPath(parent, adoption.anchor),
                    QStringLiteral("The legacy adoption receipt does not belong to this installation"));
            const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, *anchorGen);
            if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
                throw StoreGeneration::Refusal(child(joinPath(parent, adoption.anchor), "activation-receipt.cbor"),
                    QStringLiteral("The adopted legacy generation carries an unexpected activation receipt"));
            if (operations.contains(adoptionOp)
                || (requirePriorOperation
                    && (expectedPriorOperation.empty() || expectedPriorOperation != adoptionOp)))
                throw StoreGeneration::Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                    QStringLiteral("This generation does not descend from the local legacy adoption"));
            return *head;
        }
        if (hops >= kMaxActivationLineageDepth)
            throw StoreGeneration::Refusal(joinPath(parent, generation),
                QStringLiteral("Activation receipt lineage exceeds the maximum depth"));
        if (!visited.insert(cursor).second)
            throw StoreGeneration::Refusal(joinPath(parent, QString::fromStdString(cursor)),
                QStringLiteral("This generation does not descend from the local legacy adoption"));
        const auto currentName = QString::fromStdString(cursor);
        const auto activation = validateSuccessorReceipt(profile, parent, adoption.anchor, currentName);
        if (hops == 0) {
            if (const auto validStores = HistoryPath::verifyActivationSelectionStores(profile, activation); !validStores)
                throw StoreGeneration::Refusal(child(joinPath(parent, currentName), "activation-receipt.cbor"),
                    QString::fromStdString(validStores.error().detail));
        } else {
            if (const auto validStores = HistoryPath::verifyOptionalAncestorStores(profile, activation); !validStores)
                throw StoreGeneration::Refusal(child(joinPath(parent, currentName), "activation-receipt.cbor"),
                    QString::fromStdString(validStores.error().detail));
        }
        if (!operations.insert(activation.operation).second)
            throw StoreGeneration::Refusal(child(joinPath(parent, currentName), "activation-receipt.cbor"),
                QStringLiteral("This generation does not descend from the local legacy adoption"));
        if (hops > 0 && requirePriorOperation
            && (expectedPriorOperation.empty() || expectedPriorOperation != activation.operation))
            throw StoreGeneration::Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                QStringLiteral("This generation does not descend from the local legacy adoption"));
        if (hops == 0)
            head = activation;
        ++hops;
        requirePriorOperation = activation.version >= 2;
        expectedPriorOperation = activation.priorOperation;
        cursor = activation.priorGeneration.text();
    }
}

enum class LegacyAdoptionStatus { None, Interrupted, Selected, RolledBack };

struct InspectedLegacyAdoption {
    LegacyAdoptionStatus status = LegacyAdoptionStatus::None;
    ValidatedAdoption adoption;
};

InspectedLegacyAdoption inspectLegacyAdoption(const AppPaths::Profile &profile)
{
    using namespace muzaiten::domain;
    const auto parent = child(profile.data, "generations");
    const auto adoptionPath = child(parent, legacyAdoptionName);
    const auto rollbackPath = child(parent, legacyRollbackName);
    if (!entryPresent(adoptionPath)) {
        if (entryPresent(rollbackPath))
            throw StoreGeneration::Refusal(rollbackPath, QStringLiteral("Invalid legacy rollback receipt"));
        return {};
    }
    const auto receipt = readBridgeReceipt(adoptionPath);
    if (!receipt) throw StoreGeneration::Refusal(adoptionPath, QStringLiteral("Invalid legacy adoption receipt"));

    const auto selectedPath = child(parent, selectedGenerationName);
    const auto selected = HistoryPath::readSelectedGeneration(profile);
    const bool selectedMissing = !selected && selected.error().code == CoreErrorCode::Unopened;
    if (!selected && !selectedMissing)
        throw StoreGeneration::Refusal(selectedPath, QString::fromStdString(selected.error().detail));

    const auto rollback = HistoryPath::readLegacyRollback(profile);
    const bool rollbackMissing = !rollback && rollback.error().code == CoreErrorCode::Unopened;
    if (!rollback && !rollbackMissing)
        throw StoreGeneration::Refusal(rollbackPath, QString::fromStdString(rollback.error().detail));

    if (selectedMissing && rollbackMissing) {
        const auto adoption = validateAdoptionReceipt(profile, parent, adoptionPath, *receipt, false);
        return {LegacyAdoptionStatus::Interrupted, adoption};
    }
    if (selected && rollback)
        throw StoreGeneration::Refusal(parent, QStringLiteral("The current selector differs from the reviewed legacy adoption"));

    const auto adoption = validateAdoptionReceipt(profile, parent, adoptionPath, *receipt, true);
    if (rollback) {
        if (rollback->generation.text() != adoption.anchor.toStdString() ||
            rollback->operation != adoption.operation.toStdString() ||
            !rollback->priorGeneration.empty())
            throw StoreGeneration::Refusal(rollbackPath, QStringLiteral("The legacy rollback receipt does not match the reviewed adoption"));
        return {LegacyAdoptionStatus::RolledBack, adoption};
    }

    const auto selectedGen = QString::fromStdString(selected->generation.text());
    if (selectedGen == adoption.anchor) {
        if (selected->operation != adoption.operation.toStdString() || !selected->priorGeneration.empty())
            throw StoreGeneration::Refusal(selectedPath, QStringLiteral("The current selector differs from the reviewed legacy adoption"));
        const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, selected->generation);
        if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
            throw StoreGeneration::Refusal(child(joinPath(parent, selectedGen), "activation-receipt.cbor"),
                QStringLiteral("The adopted legacy generation carries an unexpected activation receipt"));
    } else {
        if (selected->operation.empty() || selected->priorGeneration.empty() ||
            selected->priorGeneration == selected->generation.text())
            throw StoreGeneration::Refusal(selectedPath, QStringLiteral("The current selector differs from the reviewed legacy adoption"));
        const auto activation = validateLegacySuccessorChain(profile, parent, adoption, selectedGen);
        if (selected->operation != activation.operation ||
            selected->priorGeneration != activation.priorGeneration.text() ||
            activation.installedGeneration.text() != selected->generation.text() ||
            activation.legacyAdoption != adoption.anchor.toStdString())
            throw StoreGeneration::Refusal(selectedPath, QStringLiteral("The current selector differs from the reviewed legacy adoption"));
    }
    return {LegacyAdoptionStatus::Selected, adoption};
}

}

LegacySource::ProfileLease::ProfileLease(const StoreGeneration &generation, bool create)
{
    const auto path = AppPaths::stateDir(generation.profile(), create);
    const std::string encoded = path.toStdString();
    const int fd = ::open(encoded.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && !create && errno == ENOENT) return;
    if (fd >= 0 && ::flock(fd, LOCK_SH | LOCK_NB) == 0) {
        m_fd = fd;
        return;
    }
    if (fd >= 0) ::close(fd);
    throw StoreGeneration::Refusal(path, QStringLiteral("Cannot acquire the profile lease. Close Muzaiten and offline tools."));
}

LegacySource::ProfileLease::~ProfileLease()
{
    if (m_fd >= 0) ::close(m_fd);
}

bool StoreGeneration::interruptedLegacyAdoption(const AppPaths::Profile &profile)
{
    return inspectLegacyAdoption(profile).status == LegacyAdoptionStatus::Interrupted;
}

QString StoreGeneration::legacyAdoptionAnchor(const AppPaths::Profile &profile, const QString &generation)
{
    using namespace muzaiten::domain;
    const auto parent = child(profile.data, "generations");
    const auto name = child(parent, legacyAdoptionName);
    const auto inspected = inspectLegacyAdoption(profile);
    if (inspected.status == LegacyAdoptionStatus::None) return {};
    if (inspected.status == LegacyAdoptionStatus::Interrupted)
        throw Refusal(parent, QStringLiteral("Finish the interrupted legacy adoption before opening the library"));
    const auto parsedGen = GenerationId::parse(generation.toStdString());
    if (!parsedGen)
        throw Refusal(name, QStringLiteral("The legacy adoption receipt does not belong to this installation"));
    if (inspected.adoption.anchor == generation) {
        const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, *parsedGen);
        if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
            throw Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                QStringLiteral("The adopted legacy generation carries an unexpected activation receipt"));
        return inspected.adoption.anchor;
    }
    validateLegacySuccessorChain(profile, parent, inspected.adoption, generation);
    return inspected.adoption.anchor;
}

AppPaths::Profile StoreGeneration::bridgeRuntimeProfile(const AppPaths::Profile &profile, const QString &anchor)
{
    const auto root = joinPath(profile.data, QStringLiteral("generations/") + anchor + QStringLiteral("/bridge-runtime"));
    const auto parent = profile.root.isEmpty() ? StorePaths::ordinaryDataRoot(profile) : StorePaths::isolatedRoot(profile);
    const auto native = StorePaths::contained(root, parent);
    if (native != StorePaths::absolute(root))
        throw StoreGeneration::Refusal(root, QStringLiteral("The bridge runtime directory uses an alias"));
    AppPaths::Profile result{root, child(root, "data"), child(root, "state"), child(root, "cache"), child(root, "config")};
    result.protectedExplicitPaths = profile.protectedExplicitPaths;
    const auto protectExplicit = [&result](const QString &path, bool isExplicit) {
        if (isExplicit && !path.isEmpty() && !result.protectedExplicitPaths.contains(path)) {
            result.protectedExplicitPaths.append(path);
        }
    };
    protectExplicit(profile.data, profile.dataExplicit);
    protectExplicit(profile.state, profile.stateExplicit);
    protectExplicit(profile.cache, profile.cacheExplicit);
    protectExplicit(profile.config, profile.configExplicit);
    validateContainedProfile(result, native, {});
    return result;
}

std::optional<AppPaths::Profile> StoreGeneration::legacyContinuityProfile() const
{
    const auto inspected = inspectLegacyAdoption(m_profile);
    if (inspected.status == LegacyAdoptionStatus::None ||
        inspected.status == LegacyAdoptionStatus::Interrupted ||
        !inspected.adoption.deliveryContinuity)
        return {};
    auto profile = bridgeProfile(m_profile, inspected.adoption.anchor);
    const auto path = child(profile.state, "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(path, StorePaths::absolute(profile.root), true);
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(path.toStdString()), ec))
        throw Refusal(path, QStringLiteral("The adopted installation's delivery ledger is missing"));
    return profile;
}

QString StoreGeneration::legacySourceIdentity() const
{
    return computeLegacySourceIdentity(m_profile);
}

bool StoreGeneration::matchesLegacySourceIdentity(const QString &expected) const
{
    if (expected.isEmpty()) return false;
    if (expected == computeLegacySourceIdentity(m_profile)) return true;
    const auto legacyCurrent = computeLegacySourceIdentityLegacy(m_profile, std::nullopt, 0);
    if (legacyCurrent.has_value() && expected == *legacyCurrent) return true;
    const auto inspected = inspectLegacyAdoption(m_profile);
    if (inspected.adoption.legacyAnonymousDev.has_value()) {
        const auto legacyReboot = computeLegacySourceIdentityLegacy(
            m_profile, inspected.adoption.legacyAnonymousDev, inspected.adoption.fsid);
        if (legacyReboot.has_value() && expected == *legacyReboot) return true;
    }
    return false;
}

StoreGeneration StoreGeneration::select()
{
    return select({}, DomainSelection::Enabled);
}

StoreGeneration StoreGeneration::select(const QStringList &explicitStorePaths, DomainSelection domain)
{
    auto profile = AppPaths::resolveProfile();
    using namespace muzaiten::domain;
    if (const auto stageCheck = HistoryPath::checkNotUnpublishedFreshRestoreStage(profile); !stageCheck)
        throw Refusal(profile.root.isEmpty() ? profile.data : profile.root,
            QString::fromStdString(stageCheck.error().detail));
    for (const auto &explicitPath : explicitStorePaths) {
        if (explicitPath.isEmpty()) continue;
        AppPaths::Profile explicitProfile;
        explicitProfile.data = explicitPath;
        if (const auto stageCheck = HistoryPath::checkNotUnpublishedFreshRestoreStage(explicitProfile); !stageCheck)
            throw Refusal(explicitPath, QString::fromStdString(stageCheck.error().detail));
    }
    auto request = qEnvironmentVariable("MUZAITEN_STORE_GENERATION").trimmed();
    const bool ordinary = profile.root.isEmpty();
    const auto parent = child(profile.data, "generations");
    const auto checkInterrupted = [&] {
        if (interruptedLegacyAdoption(profile))
            throw Refusal(parent, QStringLiteral("Finish the interrupted legacy adoption before opening the library"));
    };
    std::shared_ptr<LegacySource::ProfileLease> selectorLease;
    if (domain != DomainSelection::LegacyBridge) {
        if (ordinary && request.isEmpty()) {
            // Hold the source lease while choosing and using either side of the switch.
            selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            if (entryPresent(child(parent, selectedGenerationName))) {
                request = QStringLiteral("selected");
            } else {
                checkInterrupted();
            }
        } else if (request.isEmpty() || request == QLatin1String("legacy")) {
            selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            checkInterrupted();
        }
    }
    if (!request.isEmpty() && request != QLatin1String("legacy")) {
        const bool hasAdoption = entryPresent(child(parent, legacyAdoptionName));
        const bool hasSelected = entryPresent(child(parent, selectedGenerationName));
        if (ordinary && (hasAdoption || hasSelected)) {
            StorePaths::ordinaryDataRoot(profile);
        } else {
            validateDarkProfile(profile, explicitStorePaths);
        }
        if (domain != DomainSelection::LegacyBridge) {
            if (!selectorLease) selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            checkInterrupted();
        }
        if (domain != DomainSelection::Unavailable) {
            std::optional<GenerationId> id;
            const bool pointer = request == QLatin1String("selected");
            if (!selectorLease) selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            if (pointer) {
                auto selected = HistoryPath::readSelectedGeneration(profile);
                if (!selected) throw Refusal(profile.installationPath(), QString::fromStdString(selected.error().detail));
                if (!hasAdoption) {
                    if (const auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                        throw Refusal(child(parent, selectedGenerationName),
                            QString::fromStdString(valid.error().detail));
                }
                id = std::move(selected->generation);
            } else if (auto parsed = GenerationId::parse(request.toStdString())) {
                if (ordinary && !hasAdoption) {
                    auto selected = HistoryPath::readSelectedGeneration(profile);
                    if (!selected) throw Refusal(profile.installationPath(), QString::fromStdString(selected.error().detail));
                    if (const auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                        throw Refusal(child(parent, selectedGenerationName),
                            QString::fromStdString(valid.error().detail));
                    bool inLineage = parsed->text() == selected->generation.text();
                    GenerationId cursor = selected->generation;
                    for (int hop = 0; !inLineage && hop <= kMaxActivationLineageDepth; ++hop) {
                        const auto activation = HistoryPath::readActivationSelectionReceipt(profile, cursor);
                        if (!activation) break;
                        cursor = activation->priorGeneration;
                        if (parsed->text() == cursor.text()) inLineage = true;
                    }
                    if (!inLineage)
                        throw Refusal(profile.installationPath(),
                            QStringLiteral("Store generation '%1' is not in the selected lineage").arg(request));
                }
                id = std::move(*parsed);
            }
            if (id) {
                auto path = HistoryPath::checked(profile, *id);
                if (!path) throw Refusal(profile.installationPath(), QString::fromStdString(path.error().detail));
                if (const auto stageCheck = HistoryPath::checkNotUnpublishedRestoreStage(profile, *id); !stageCheck)
                    throw Refusal(child(parent, ".muzaiten-restore.owner"),
                        QString::fromStdString(stageCheck.error().detail));
                if (path->storesExist()) {
                    const auto genName = QString::fromStdString(id->text());
                    StorePaths::contained(joinPath(profile.cache, QStringLiteral("search-index-%1.cache").arg(genName)),
                                          ordinary ? StorePaths::resolvedPath(profile.cache) : StorePaths::isolatedRoot(profile));
                    StoreGeneration selection(std::move(profile));
                    const auto anchor = legacyAdoptionAnchor(selection.m_profile, genName);
                    if (!anchor.isEmpty()) selection.m_bridgeRuntime = bridgeProfile(selection.m_profile, anchor);
                    if (ordinary) {
                        for (const auto &file : explicitStorePaths) {
                            if (file.isEmpty()) continue;
                            if (file != selection.features(false) && file != selection.library(false).path() &&
                                file != selection.settings(false).path())
                                throw Refusal(file, anchor.isEmpty()
                                    ? QStringLiteral("Explicit database path differs from the selected installation")
                                    : QStringLiteral("Explicit database path differs from the adopted installation"));
                            const auto fileDir = StorePaths::absolute(file).parent_path();
                            StorePaths::checkDatabase(file, fileDir, true);
                        }
                    }
                    selection.m_selected = std::make_shared<const HistoryPath>(std::move(*path));
                    selection.m_selectorLease = std::move(selectorLease);
                    return selection;
                }
                if (pointer)
                    throw Refusal(profile.installationPath(), QStringLiteral("Selected store generation '%1' does not exist")
                                                    .arg(QString::fromStdString(id->text())));
            }
        }
        throw Refusal(profile.installationPath(), QStringLiteral("Store generation '%1' is unavailable in this build").arg(request));
    }
    StoreGeneration legacy(std::move(profile));
    legacy.m_selectorLease = std::move(selectorLease);
    return legacy;
}

StoreGeneration StoreGeneration::process(const QStringList &explicitStorePaths, DomainSelection domain)
{
    static const auto selection = [&explicitStorePaths, domain]() -> std::expected<StoreGeneration, Refusal> {
        try {
            return select(explicitStorePaths, domain);
        } catch (const Refusal &failure) {
            return std::unexpected(failure);
        }
    }();
    if (!selection) throw selection.error();
    static const bool bound = [] {
        auto paths = selection->runtimeProfile();
        if (selection->legacyBridge() && selection->profile().root.isEmpty()) {
            paths.config = selection->profile().config;
            paths.configExplicit = selection->profile().configExplicit;
            paths.cache = selection->profile().cache;
            paths.cacheExplicit = selection->profile().cacheExplicit;
            paths.cacheUsesConfig = selection->profile().cacheUsesConfig;
        }
        AppPaths::useProcessProfile(paths);
        return true;
    }();
    Q_UNUSED(bound);
    return *selection;
}

void StoreGeneration::checkAdoptionProfile() const
{
    if (!m_profile.root.isEmpty()) {
        checkIsolatedProfile();
        return;
    }
    const auto data = StorePaths::ordinaryDataRoot(m_profile);
    for (const auto *name : {libraryName, playlistsName, historyName})
        StorePaths::checkDatabase(child(m_profile.data, name), data, true);
    StorePaths::checkDatabase(child(m_profile.state, settingsName), StorePaths::absolute(m_profile.state), true);
}

void StoreGeneration::checkIsolatedProfile() const
{
    validateDarkProfile(m_profile, {});
}

std::shared_ptr<const muzaiten::domain::CorePath> StoreGeneration::selectedCore() const
{
    return m_selected ? std::shared_ptr<const muzaiten::domain::CorePath>(m_selected, &m_selected->corePath())
                      : nullptr;
}

StoreFile StoreGeneration::library(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(runtimeProfile(), create), libraryName));
}

StoreFile StoreGeneration::playlists(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(m_profile, create), playlistsName));
}

StoreFile StoreGeneration::history(bool create) const
{
    return StoreFile(child(AppPaths::dataDir(m_profile, create), historyName));
}

StoreFile StoreGeneration::settings(bool create) const
{
    return StoreFile(child(AppPaths::stateDir(runtimeProfile(), create), settingsName));
}

StoreFile StoreGeneration::scrobbleDelivery() const
{
    const auto &active = runtimeProfile();
    const auto state = AppPaths::stateDir(active, false);
    std::filesystem::path root;
    if (m_bridgeRuntime) {
        root = StorePaths::absolute(m_bridgeRuntime->root);
    } else if (active.root.isEmpty()) {
        (void)StorePaths::ordinaryDataRoot(active);
        root = StorePaths::resolvedPath(state);
        if (StorePaths::absolute(state) != root)
            throw Refusal(state, QStringLiteral("Store path uses an alias"));
    } else {
        root = StorePaths::isolatedRoot(active);
    }
    StorePaths::contained(state, root);
    const auto path = child(state, "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(path, root, true);
    const auto privateMode = [](const QString &p) {
        struct stat st{};
        const std::string encoded = p.toStdString();
        if (::stat(encoded.c_str(), &st) != 0) return errno == ENOENT;
        return (st.st_mode & 0077) == 0;
    };
    const std::filesystem::path stateFs(state.toStdString());
    if (!muzaiten::native::ensureDir(stateFs) || ::chmod(stateFs.c_str(), 0700) != 0)
        throw Refusal(state, QStringLiteral("Scrobble delivery requires a private state directory"));
    for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")}) {
        if (!privateMode(path + suffix))
            throw Refusal(path, QStringLiteral("Scrobble delivery database permissions are not private"));
    }
    return StoreFile(path);
}

QString StoreGeneration::features(bool create) const
{
    return child(AppPaths::dataDir(m_profile, create), featuresName);
}

QString StoreGeneration::artwork(bool create) const
{
    return child(AppPaths::cacheDir(m_profile, create), artworkName);
}
