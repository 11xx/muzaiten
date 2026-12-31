#include "app/StoreGeneration.h"
#include "domain/CheckpointRestore.h"
#include "domain/HistoryStore.h"
#include "domain/LegacyPreparation.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <expected>
#include <fcntl.h>
#include <filesystem>
#include <set>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

constexpr auto libraryName = "library.sqlite";
constexpr auto playlistsName = "playlists.sqlite";
constexpr auto historyName = "history.sqlite";
constexpr auto settingsName = "state.sqlite";
constexpr auto featuresName = "features.sqlite";
constexpr auto artworkName = "artwork.sqlite";
constexpr auto selectedGenerationName = "selected.cbor";

std::string child(std::string_view dir, std::string_view name)
{
    if (dir.empty()) return std::string(name);
    if (dir.back() == '/') return std::string(dir) + std::string(name);
    std::string out;
    out.reserve(dir.size() + 1 + name.size());
    out.append(dir);
    out.push_back('/');
    out.append(name);
    return out;
}

std::string joinPath(std::string_view dir, std::string_view leaf)
{
    if (dir.empty()) return std::string(leaf);
    if (leaf.empty()) return std::string(dir);
    if (leaf.front() == '/') return std::string(leaf);
    return child(dir, leaf);
}

void validateContainedProfile(const AppPaths::Profile &profile, const std::filesystem::path &root,
                              const std::vector<std::string> &explicitStorePaths)
{
    using namespace StorePaths;
    for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        contained(dir, root);
        std::error_code ec;
        const std::filesystem::path p(dir);
        if (std::filesystem::exists(p, ec) && !std::filesystem::is_directory(p, ec)) {
            throw StoreGeneration::Refusal(dir, "The isolated store directory is not a directory");
        }
    }
    std::vector<std::string> profileStores{
        child(profile.data, libraryName), child(profile.data, playlistsName),
        child(profile.data, historyName), child(profile.data, featuresName),
        child(profile.state, settingsName), child(profile.state, "extensions.sqlite"),
        child(profile.cache, artworkName), child(profile.cache, "semantic-query.sqlite"),
    };
    profileStores.insert(profileStores.end(), explicitStorePaths.begin(), explicitStorePaths.end());
    for (const auto &db : profileStores) {
        if (db.empty()) continue;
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

void validateDarkProfile(const AppPaths::Profile &profile, const std::vector<std::string> &explicitStorePaths)
{
    using namespace StorePaths;
    const auto root = isolatedRoot(profile);
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &file : {child(ordinary.data, libraryName), child(ordinary.data, playlistsName),
                             child(ordinary.data, historyName), child(ordinary.state, settingsName)}) {
        if (within(resolvedPath(file), root)) {
            throw StoreGeneration::Refusal(profile.root, "The isolated state root overlaps the ordinary profile");
        }
    }
    validateContainedProfile(profile, root, explicitStorePaths);
}

bool entryPresent(const std::string &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0) return true;
    if (errno == ENOENT) return false;
    throw StoreGeneration::Refusal(path, "Cannot inspect the installation's library selection");
}

std::string storeRequest()
{
    const char *raw = std::getenv("MUZAITEN_STORE_GENERATION");
    return raw ? std::string(muzaiten::native::trim(raw)) : std::string();
}

void refuseEntries(const std::string &directory, const std::vector<std::string_view> &stores,
    const std::vector<std::string_view> &records)
{
    DIR *stream = ::opendir(directory.c_str());
    if (!stream && errno == ENOENT) return;
    const auto unreadable = [&] {
        return StoreGeneration::Refusal(directory, "Cannot tell whether this directory holds a library");
    };
    if (!stream) throw unreadable();
    const std::unique_ptr<DIR, int (*)(DIR *)> guard(stream, ::closedir);
    errno = 0;
    while (const auto *entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        const bool store = std::ranges::any_of(stores, [&](std::string_view main) {
            if (!name.starts_with(main)) return false;
            const auto suffix = name.substr(main.size());
            return suffix.empty() || suffix == "-wal" || suffix == "-shm" || suffix.starts_with("-journal")
                || suffix.starts_with("-mj");
        });
        if (store || std::ranges::any_of(records, [&](std::string_view record) { return name.starts_with(record); }))
            throw StoreGeneration::Refusal(child(directory, name),
                "This profile already holds a library or a part of one, so no new library was created");
        errno = 0;
    }
    if (errno != 0) throw unreadable();
}

// Everything outside the generations directory that a library leaves behind.
void refuseExistingLibrary(const AppPaths::Profile &profile)
{
    refuseEntries(profile.data, {libraryName, playlistsName, historyName}, {"legacy-return.json", "go-back-", "legacy-upgrade"});
    refuseEntries(profile.state, {settingsName, "scrobble-delivery.sqlite"}, {"go-back-"});
    if (!profile.root.empty()) refuseEntries(profile.root, {}, {"checkpoint-restore.cbor", "legacy-preparation.json"});
}

// A new installation leaves its receipt only inside its generation, so without
// this a lost pointer would open the older storage, empty. Only the one that
// was never published does not count.
void refuseLostSelection(const AppPaths::Profile &profile)
{
    const auto generations = child(profile.data, "generations");
    std::error_code ec;
    std::filesystem::directory_iterator entries(generations, ec);
    if (ec && ec != std::errc::no_such_file_or_directory)
        throw StoreGeneration::Refusal(generations, "Cannot tell whether this directory holds a library");
    for (const auto &entry : entries)
        if (entry.symlink_status(ec).type() == std::filesystem::file_type::directory
            && entryPresent(child(entry.path().native(), muzaiten::domain::newInstallationName))
            && !muzaiten::domain::isUnpublishedInstallation(profile, entry.path().filename().native()))
            throw StoreGeneration::Refusal(child(generations, selectedGenerationName),
                "The selection of this profile's library is missing");
}

// A pair that nothing selects may hold the listener's changes. Whoever asks for
// Core does not get the older library beside it without saying so.
void refuseUnselectedPair(const std::string &generations)
{
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(generations, ec))
        if (entry.symlink_status(ec).type() == std::filesystem::file_type::directory
            && muzaiten::domain::GenerationId::parse(entry.path().filename().native()))
            throw StoreGeneration::Refusal(entry.path().native(), "A new library is present that is not selected, and it may "
                "hold your changes. To open the older library instead, use MUZAITEN_STORE_GENERATION=legacy.");
    if (ec && ec != std::errc::no_such_file_or_directory)
        throw StoreGeneration::Refusal(generations, "Cannot tell whether this directory holds a library");
}

std::uint64_t filesystemIdForPath(const std::string &native)
{
    struct statfs sfs{};
    if (::statfs(native.c_str(), &sfs) != 0) return 0;
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
    const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
    return (hi << 32) | lo;
}

std::string stableVolumePrefix(const std::string &native, const struct stat &info)
{
    if (const auto fsid = filesystemIdForPath(native); fsid != 0) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "fsid:%016llx", static_cast<unsigned long long>(fsid));
        return std::string(buf);
    }
    return std::to_string(static_cast<unsigned long long>(info.st_dev));
}

bool parseLegacyDevIno(std::string_view value, unsigned long long &devOut, unsigned long long &inoOut)
{
    const std::size_t sep = value.find(':');
    if (sep == std::string_view::npos || sep == 0 || sep + 1 >= value.size()
        || value.find(':', sep + 1) != std::string_view::npos) {
        return false;
    }
    unsigned long long dev = 0;
    unsigned long long ino = 0;
    const std::string_view devStr = value.substr(0, sep);
    const std::string_view inoStr = value.substr(sep + 1);
    const auto [p1, ec1] = std::from_chars(devStr.data(), devStr.data() + devStr.size(), dev, 10);
    const auto [p2, ec2] = std::from_chars(inoStr.data(), inoStr.data() + inoStr.size(), ino, 10);
    if (ec1 != std::errc{} || p1 != devStr.data() + devStr.size()
        || ec2 != std::errc{} || p2 != inoStr.data() + inoStr.size()) {
        return false;
    }
    devOut = dev;
    inoOut = ino;
    return true;
}

struct MatchedDirectoryIdentity {
    bool matched = false;
    std::optional<unsigned long long> legacyAnonymousDev;
    std::uint64_t fsid = 0;
};

MatchedDirectoryIdentity matchOwnedDirectoryIdentity(const std::string &path, std::string_view expected)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
        info.st_uid != ::geteuid() || (info.st_mode & 077))
        throw StoreGeneration::Refusal(path, "The legacy generation directory is unavailable");
    const auto fsid = filesystemIdForPath(path);
    const std::string stable = stableVolumePrefix(path, info)
        + ':' + std::to_string(static_cast<unsigned long long>(info.st_ino));
    if (expected == stable) return {true, std::nullopt, fsid};
    unsigned long long expectedDev = 0;
    unsigned long long expectedIno = 0;
    if (!parseLegacyDevIno(expected, expectedDev, expectedIno)) return {false, std::nullopt, fsid};
    if (expectedIno != static_cast<unsigned long long>(info.st_ino)) return {false, std::nullopt, fsid};
    if (expectedDev == static_cast<unsigned long long>(info.st_dev)) return {true, std::nullopt, fsid};
    // Anonymous filesystems (such as Btrfs subvolumes) allocate dynamic st_dev values
    // with major == 0 on each mount/reboot while keeping st_ino and f_fsid stable.
    if (major(static_cast<dev_t>(expectedDev)) == 0 && major(info.st_dev) == 0) {
        return {true, expectedDev, fsid};
    }
    return {false, std::nullopt, fsid};
}

struct BridgeReceipt {
    std::string raw;
    muzaiten::native::Json body;
};

std::optional<BridgeReceipt> readBridgeReceipt(const std::string &path,
    const char *problem = "Invalid legacy adoption receipt")
{
    const auto ref = [&] { return StoreGeneration::Refusal(path, problem); };
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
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
    std::string data(static_cast<std::size_t>(stamp.st_size), '\0');
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::read(fd, data.data() + offset, data.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    data.resize(offset);
    auto report = muzaiten::native::parseJson(data);
    if (!report || !report->is_object() || report->empty()) throw ref();
    return BridgeReceipt{std::move(data), std::move(*report)};
}

AppPaths::Profile bridgeProfile(const AppPaths::Profile &profile, std::string_view anchor)
{
    return StoreGeneration::bridgeRuntimeProfile(profile, anchor);
}

bool validOperationId(std::string_view operation)
{
    return !operation.empty() && operation.size() <= 128 &&
        operation.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ-_") == std::string_view::npos;
}

std::string computeLegacySourceIdentity(const AppPaths::Profile &profile)
{
    muzaiten::native::Sha256Hasher identity;
    const auto data = AppPaths::dataDir(profile, false);
    const auto state = AppPaths::stateDir(profile, false);
    for (const auto &path : {child(data, libraryName), child(data, playlistsName), child(data, historyName),
                            child(state, settingsName)}) {
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
            info.st_nlink != 1)
            throw StoreGeneration::Refusal(path, "The original legacy store cannot be verified");
        identity.update(path);
        identity.update(std::string_view("\0", 1));
        const std::string vol = stableVolumePrefix(path, info)
            + ':' + std::to_string(static_cast<unsigned long long>(info.st_ino));
        identity.update(vol);
        identity.update(std::string_view("\0", 1));
    }
    return identity.finalizeHex();
}

std::optional<std::string> computeLegacySourceIdentityLegacy(const AppPaths::Profile &profile,
    std::optional<unsigned long long> anonymousDevOverride, std::uint64_t requiredFsid)
{
    muzaiten::native::Sha256Hasher identity;
    const auto data = AppPaths::dataDir(profile, false);
    const auto state = AppPaths::stateDir(profile, false);
    for (const auto &path : {child(data, libraryName), child(data, playlistsName), child(data, historyName),
                            child(state, settingsName)}) {
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
            info.st_nlink != 1)
            throw StoreGeneration::Refusal(path, "The original legacy store cannot be verified");
        unsigned long long dev = static_cast<unsigned long long>(info.st_dev);
        if (anonymousDevOverride.has_value()) {
            if (major(info.st_dev) != 0) return std::nullopt;
            if (requiredFsid != 0 && filesystemIdForPath(path) != requiredFsid) return std::nullopt;
            dev = *anonymousDevOverride;
        }
        identity.update(path);
        identity.update(std::string_view("\0", 1));
        const std::string devIno = std::to_string(dev)
            + ':' + std::to_string(static_cast<unsigned long long>(info.st_ino));
        identity.update(devIno);
        identity.update(std::string_view("\0", 1));
    }
    return identity.finalizeHex();
}

struct ValidatedAdoption {
    std::string anchor;
    std::string operation;
    bool deliveryContinuity = false;
    std::optional<unsigned long long> legacyAnonymousDev;
    std::uint64_t fsid = 0;
    bool settled = false;
    std::string sourceIdentity, listener, coreOrigin, historyOrigin;
    muzaiten::native::Json settledReceipt;

    bool ownsPair(const muzaiten::domain::HistoryPath &pair) const
    {
        return !listener.empty() && !coreOrigin.empty() && !historyOrigin.empty()
            && pair.matchesIdentity(listener, coreOrigin, historyOrigin);
    }
};

// The digest binds the settled receipt to the reviewed adoption, so an edited
// adoption receipt is refused without comparing anything outside the pair.
muzaiten::native::Json settledReceiptFor(const BridgeReceipt &adoption)
{
    using namespace muzaiten::native;
    return Json{
        {"schema", "muzaiten-legacy-settled/1"},
        {"operation", getString(getObjectOrEmpty(adoption.body, "input"), "operation")},
        {"generation", getString(adoption.body, "generation")},
        {"listener", getString(adoption.body, "listener")},
        {"core_origin", getString(adoption.body, "core_origin")},
        {"history_origin", getString(adoption.body, "history_origin")},
        {"adoption_sha256", sha256Hex(adoption.raw)},
    };
}

enum class AdoptionCheck { Uninstalled, InPlace, Settled };

ValidatedAdoption validateAdoptionReceipt(const AppPaths::Profile &profile, const std::string &parent,
    const std::string &adoptionPath, const BridgeReceipt &adoption, AdoptionCheck check)
{
    const auto &receipt = adoption.body;
    using namespace muzaiten::domain;
    using namespace muzaiten::native;
    const auto input = getObjectOrEmpty(receipt, "input");
    const auto anchor = getString(receipt, "generation");
    const auto operation = getString(input, "operation");
    const auto *homeVal = findField(input, "home");
    if (getString(receipt, "schema") != "muzaiten-legacy-preparation/2" ||
        getString(receipt, "prior_selector") != "legacy" ||
        !homeVal || !homeVal->is_string() ||
        (check != AdoptionCheck::Settled && homeVal->get_ref<const std::string &>() != profile.installationPath()) ||
        !GenerationId::parse(anchor) || !validOperationId(operation))
        throw StoreGeneration::Refusal(adoptionPath, "The legacy adoption receipt does not belong to this installation");
    std::optional<unsigned long long> legacyAnonymousDev;
    std::uint64_t fsid = 0;
    if (check == AdoptionCheck::InPlace) {
        const auto dirMatch = matchOwnedDirectoryIdentity(joinPath(parent, anchor),
            getString(receipt, "generation_identity"));
        if (!dirMatch.matched)
            throw StoreGeneration::Refusal(adoptionPath, "The legacy adoption receipt does not belong to this installation");
        legacyAnonymousDev = dirMatch.legacyAnonymousDev;
        fsid = dirMatch.fsid;
        const auto expectedSource = getString(input, "source_identity");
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
            throw StoreGeneration::Refusal(adoptionPath, "The selected library belongs to another legacy installation");
    }
    return {anchor, operation, getBool(receipt, "delivery_continuity", false), legacyAnonymousDev, fsid,
        check == AdoptionCheck::Settled, getString(input, "source_identity"), getString(receipt, "listener"),
        getString(receipt, "core_origin"), getString(receipt, "history_origin"), settledReceiptFor(adoption)};
}

muzaiten::domain::ActivationSelectionReceipt validateSuccessorReceipt(const AppPaths::Profile &profile,
    const std::string &parent, const ValidatedAdoption &adoption, const std::string &generation)
{
    using namespace muzaiten::native;
    const auto &anchor = adoption.anchor;
    const auto directory = joinPath(parent, generation);
    const auto successorFile = child(directory, muzaiten::domain::legacySuccessorName);
    const auto receipt = readBridgeReceipt(successorFile);
    const auto *successor = receipt ? &receipt->body : nullptr;
    const auto *homeVal = successor ? findField(*successor, "home") : nullptr;
    if (!successor || getString(*successor, "schema") != "muzaiten-legacy-successor/1" ||
        getString(*successor, "anchor") != anchor || getString(*successor, "generation") != generation ||
        !homeVal || !homeVal->is_string() ||
        (!adoption.settled &&
            (homeVal->get_ref<const std::string &>() != profile.installationPath() ||
             !matchOwnedDirectoryIdentity(directory, getString(*successor, "generation_identity")).matched)))
        throw StoreGeneration::Refusal(successorFile, "This generation does not descend from the local legacy adoption");
    const auto parsedGeneration = muzaiten::domain::GenerationId::parse(generation);
    if (!parsedGeneration)
        throw StoreGeneration::Refusal(successorFile, "This generation does not descend from the local legacy adoption");
    const auto activation = muzaiten::domain::HistoryPath::readActivationSelectionReceipt(profile, *parsedGeneration);
    if (!activation ||
        activation->installedGeneration.text() != parsedGeneration->text() ||
        activation->priorGeneration.text() == parsedGeneration->text() ||
        activation->legacyAdoption != anchor)
        throw StoreGeneration::Refusal(child(directory, "activation-receipt.cbor"),
            "This generation does not descend from the local legacy adoption");
    return *activation;
}

muzaiten::domain::ActivationSelectionReceipt validateLegacySuccessorChain(const AppPaths::Profile &profile,
    const std::string &parent, const ValidatedAdoption &adoption, const std::string &generation)
{
    using namespace muzaiten::domain;
    const auto &anchorText = adoption.anchor;
    const auto &adoptionOp = adoption.operation;
    std::set<std::string> visited;
    std::set<std::string> operations;
    std::string cursor = generation;
    int hops = 0;
    bool requirePriorOperation = false;
    std::string expectedPriorOperation;
    std::optional<ActivationSelectionReceipt> head;
    for (;;) {
        if (cursor == anchorText) {
            if (hops == 0)
                throw StoreGeneration::Refusal(joinPath(parent, generation),
                    "This generation does not descend from the local legacy adoption");
            const auto anchorGen = GenerationId::parse(anchorText);
            if (!anchorGen)
                throw StoreGeneration::Refusal(joinPath(parent, adoption.anchor),
                    "The legacy adoption receipt does not belong to this installation");
            const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, *anchorGen);
            if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
                throw StoreGeneration::Refusal(child(joinPath(parent, adoption.anchor), "activation-receipt.cbor"),
                    "The adopted legacy generation carries an unexpected activation receipt");
            if (operations.contains(adoptionOp)
                || (requirePriorOperation
                    && (expectedPriorOperation.empty() || expectedPriorOperation != adoptionOp)))
                throw StoreGeneration::Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                    "This generation does not descend from the local legacy adoption");
            return *head;
        }
        if (hops >= kMaxActivationLineageDepth)
            throw StoreGeneration::Refusal(joinPath(parent, generation),
                "Activation receipt lineage exceeds the maximum depth");
        if (!visited.insert(cursor).second)
            throw StoreGeneration::Refusal(joinPath(parent, cursor),
                "This generation does not descend from the local legacy adoption");
        const auto activation = validateSuccessorReceipt(profile, parent, adoption, cursor);
        if (hops == 0) {
            if (const auto validStores = HistoryPath::verifyActivationSelectionStores(profile, activation); !validStores)
                throw StoreGeneration::Refusal(child(joinPath(parent, cursor), "activation-receipt.cbor"),
                    validStores.error().detail);
        } else {
            if (const auto validStores = HistoryPath::verifyOptionalAncestorStores(profile, activation); !validStores)
                throw StoreGeneration::Refusal(child(joinPath(parent, cursor), "activation-receipt.cbor"),
                    validStores.error().detail);
        }
        if (!operations.insert(activation.operation).second)
            throw StoreGeneration::Refusal(child(joinPath(parent, cursor), "activation-receipt.cbor"),
                "This generation does not descend from the local legacy adoption");
        if (hops > 0 && requirePriorOperation
            && (expectedPriorOperation.empty() || expectedPriorOperation != activation.operation))
            throw StoreGeneration::Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                "This generation does not descend from the local legacy adoption");
        if (hops == 0)
            head = activation;
        ++hops;
        requirePriorOperation = activation.version >= 2;
        expectedPriorOperation = activation.priorOperation;
        cursor = activation.priorGeneration.text();
    }
}

using LegacyAdoption = StoreGeneration::LegacyAdoption;

struct InspectedLegacyAdoption {
    LegacyAdoption status = LegacyAdoption::None;
    ValidatedAdoption adoption;
    bool successorSelected = false;
};

// The settled receipt only spares a start the comparison in place. One that
// cannot be used counts as absent, and the problem says why.
bool readSettledReceipt(const std::string &path, const BridgeReceipt &adoption, std::string &problem)
{
    try {
        const auto settled = readBridgeReceipt(path, "Invalid settled adoption receipt");
        if (!settled || settled->body == settledReceiptFor(adoption)) return settled.has_value();
        problem = "The settled adoption receipt does not match the legacy adoption receipt";
    } catch (const StoreGeneration::Refusal &failure) {
        problem = failure.what();
    }
    problem += " (" + path + ")";
    return false;
}

// A settled receipt speaks for the adopted pair only. Opening the old
// databases, by choice or after a rollback, always checks them in place.
InspectedLegacyAdoption inspectLegacyAdoption(const AppPaths::Profile &profile, bool opensLegacyStores = false)
{
    using namespace muzaiten::domain;
    const auto parent = child(profile.data, "generations");
    const auto adoptionPath = child(parent, legacyAdoptionName);
    const auto rollbackPath = child(parent, legacyRollbackName);
    if (!entryPresent(adoptionPath)) {
        if (entryPresent(rollbackPath))
            throw StoreGeneration::Refusal(rollbackPath, "Invalid legacy rollback receipt");
        return {};
    }
    const auto receipt = readBridgeReceipt(adoptionPath);
    if (!receipt) throw StoreGeneration::Refusal(adoptionPath, "Invalid legacy adoption receipt");

    const auto selectedPath = child(parent, selectedGenerationName);
    const auto selected = HistoryPath::readSelectedGeneration(profile);
    const bool selectedMissing = !selected && selected.error().code == CoreErrorCode::Unopened;
    if (!selected && !selectedMissing)
        throw StoreGeneration::Refusal(selectedPath, selected.error().detail);

    const auto rollback = HistoryPath::readLegacyRollback(profile);
    const bool rollbackMissing = !rollback && rollback.error().code == CoreErrorCode::Unopened;
    if (!rollback && !rollbackMissing)
        throw StoreGeneration::Refusal(rollbackPath, rollback.error().detail);

    if (selectedMissing && rollbackMissing) {
        return {LegacyAdoption::Interrupted,
            validateAdoptionReceipt(profile, parent, adoptionPath, *receipt, AdoptionCheck::Uninstalled)};
    }
    if (selected && rollback)
        throw StoreGeneration::Refusal(parent, "The current selector differs from the reviewed legacy adoption");

    std::string problem;
    const bool settled = selected && !opensLegacyStores
        && readSettledReceipt(child(parent, legacySettledName), *receipt, problem);
    const auto adoption = [&] {
        try {
            return validateAdoptionReceipt(profile, parent, adoptionPath, *receipt,
                settled ? AdoptionCheck::Settled : AdoptionCheck::InPlace);
        } catch (const StoreGeneration::Refusal &failure) {
            if (problem.empty()) throw;
            throw StoreGeneration::Refusal(failure.path, std::string(failure.what()) + ". " + problem
                + ", so the library opens only beside its original databases in " + profile.data);
        }
    }();
    if (static std::atomic_flag warned; !problem.empty() && !warned.test_and_set())
        muzaiten::native::logWarn(problem + ". The original databases were checked instead.");
    if (rollback) {
        if (rollback->generation.text() != adoption.anchor ||
            rollback->operation != adoption.operation ||
            !rollback->priorGeneration.empty())
            throw StoreGeneration::Refusal(rollbackPath, "The legacy rollback receipt does not match the reviewed adoption");
        return {LegacyAdoption::RolledBack, adoption};
    }

    const std::string &selectedGen = selected->generation.text();
    if (selectedGen == adoption.anchor) {
        if (selected->operation != adoption.operation || !selected->priorGeneration.empty())
            throw StoreGeneration::Refusal(selectedPath, "The current selector differs from the reviewed legacy adoption");
        const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, selected->generation);
        if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
            throw StoreGeneration::Refusal(child(joinPath(parent, selectedGen), "activation-receipt.cbor"),
                "The adopted legacy generation carries an unexpected activation receipt");
    } else {
        if (selected->operation.empty() || selected->priorGeneration.empty() ||
            selected->priorGeneration == selected->generation.text())
            throw StoreGeneration::Refusal(selectedPath, "The current selector differs from the reviewed legacy adoption");
        const auto activation = validateLegacySuccessorChain(profile, parent, adoption, selectedGen);
        if (selected->operation != activation.operation ||
            selected->priorGeneration != activation.priorGeneration.text() ||
            activation.installedGeneration.text() != selected->generation.text() ||
            activation.legacyAdoption != adoption.anchor)
            throw StoreGeneration::Refusal(selectedPath, "The current selector differs from the reviewed legacy adoption");
    }
    return {settled ? LegacyAdoption::Settled : LegacyAdoption::Active, adoption, selectedGen != adoption.anchor};
}

[[noreturn]] void refuseForeignPair(const std::string &path)
{
    throw StoreGeneration::Refusal(path, "The adopted library does not match its adoption receipt");
}

std::string adoptionAnchor(const AppPaths::Profile &profile, const InspectedLegacyAdoption &inspected, std::string_view generation)
{
    using namespace muzaiten::domain;
    const auto parent = child(profile.data, "generations");
    const auto name = child(parent, legacyAdoptionName);
    if (inspected.status == LegacyAdoption::None) return {};
    if (inspected.status == LegacyAdoption::Interrupted)
        throw StoreGeneration::Refusal(parent, "Finish the interrupted legacy adoption before opening the library");
    const auto parsedGen = GenerationId::parse(generation);
    if (!parsedGen)
        throw StoreGeneration::Refusal(name, "The legacy adoption receipt does not belong to this installation");
    if (inspected.adoption.anchor == generation) {
        const auto anchorAct = HistoryPath::readActivationSelectionReceipt(profile, *parsedGen);
        if (anchorAct || anchorAct.error().code != CoreErrorCode::Unopened)
            throw StoreGeneration::Refusal(child(joinPath(parent, generation), "activation-receipt.cbor"),
                "The adopted legacy generation carries an unexpected activation receipt");
        if (inspected.adoption.settled) {
            const auto pair = HistoryPath::checked(profile, *parsedGen);
            const auto &adoption = inspected.adoption;
            if (!pair || !(pair->witnessesOrigins(adoption.coreOrigin, adoption.historyOrigin) || adoption.ownsPair(*pair)))
                refuseForeignPair(joinPath(parent, generation));
        }
        return inspected.adoption.anchor;
    }
    validateLegacySuccessorChain(profile, parent, inspected.adoption, std::string(generation));
    return inspected.adoption.anchor;
}

}

LegacySource::ProfileLease::ProfileLease(const StoreGeneration &generation, bool create)
{
    const auto path = AppPaths::stateDir(generation.profile(), create);
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0 && !create && errno == ENOENT) return;
    if (fd >= 0 && ::flock(fd, LOCK_SH | LOCK_NB) == 0) {
        m_fd = fd;
        return;
    }
    if (fd >= 0) ::close(fd);
    throw StoreGeneration::Refusal(path, "Cannot acquire the profile lease. Close Muzaiten and offline tools.");
}

LegacySource::ProfileLease::~ProfileLease()
{
    if (m_fd >= 0) ::close(m_fd);
}

StoreGeneration::LegacyAdoption StoreGeneration::legacyAdoption(const AppPaths::Profile &profile)
{
    return inspectLegacyAdoption(profile).status;
}

bool StoreGeneration::settleLegacyAdoption(const AppPaths::Profile &profile)
{
    using namespace muzaiten::domain;
    const auto inspected = inspectLegacyAdoption(profile);
    if (inspected.status != LegacyAdoption::Active) return inspected.status == LegacyAdoption::Settled;

    const auto &adoption = inspected.adoption;
    const auto runtime = bridgeProfile(profile, adoption.anchor);
    std::vector<std::string> kept{child(runtime.data, libraryName), child(runtime.state, settingsName)};
    if (adoption.deliveryContinuity) {
        kept.push_back(child(runtime.state, "scrobble-delivery.sqlite"));
        kept.push_back(child(runtime.state, legacyScrobbleSettingsName));
    }
    for (const auto &path : kept) {
        const auto info = StorePaths::privateFile(path);
        if (!info || info->st_size == 0)
            throw Refusal(path, "The adopted library still needs the original databases");
    }

    const auto parent = child(profile.data, "generations");
    const auto generation = GenerationId::parse(adoption.anchor);
    const auto pair = generation ? HistoryPath::checked(profile, *generation)
                                 : CoreResult<HistoryPath>(std::unexpected(generation.error()));
    if (!pair) throw Refusal(joinPath(parent, adoption.anchor), pair.error().detail);
    // Checkpoint successors may outlive the pair they descend from.
    if (pair->storesExist() ? !adoption.ownsPair(*pair) : !inspected.successorSelected)
        refuseForeignPair(joinPath(parent, adoption.anchor));

    const auto path = child(parent, legacySettledName);
    if (const auto written = muzaiten::native::atomicWriteFile(path,
            muzaiten::native::dumpJson(adoption.settledReceipt), 0600); !written)
        throw Refusal(path, written.error());
    return true;
}

bool StoreGeneration::interruptedLegacyAdoption(const AppPaths::Profile &profile)
{
    return legacyAdoption(profile) == LegacyAdoption::Interrupted;
}

std::string StoreGeneration::legacyAdoptionAnchor(const AppPaths::Profile &profile, std::string_view generation)
{
    return adoptionAnchor(profile, inspectLegacyAdoption(profile), generation);
}

AppPaths::Profile StoreGeneration::bridgeRuntimeProfile(const AppPaths::Profile &profile, std::string_view anchor)
{
    const auto root = joinPath(profile.data, "generations/" + std::string(anchor) + "/bridge-runtime");
    const auto parent = profile.root.empty() ? StorePaths::ordinaryDataRoot(profile) : StorePaths::isolatedRoot(profile);
    const auto native = StorePaths::contained(root, parent);
    if (native != StorePaths::absolute(root))
        throw StoreGeneration::Refusal(root, "The bridge runtime directory uses an alias");
    AppPaths::Profile result{root, child(root, "data"), child(root, "state"), child(root, "cache"), child(root, "config")};
    result.protectedExplicitPaths = profile.protectedExplicitPaths;
    const auto protectExplicit = [&result](const std::string &path, bool isExplicit) {
        if (isExplicit && !path.empty()
            && std::ranges::find(result.protectedExplicitPaths, path) == result.protectedExplicitPaths.end()) {
            result.protectedExplicitPaths.push_back(path);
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
    const auto inspected = inspectLegacyAdoption(m_profile, !m_selected);
    if (inspected.status == LegacyAdoption::None ||
        inspected.status == LegacyAdoption::Interrupted ||
        !inspected.adoption.deliveryContinuity)
        return {};
    auto profile = bridgeProfile(m_profile, inspected.adoption.anchor);
    const auto path = child(profile.state, "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(path, StorePaths::absolute(profile.root), true);
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::path(path), ec))
        throw Refusal(path, "The adopted installation's delivery ledger is missing");
    return profile;
}

std::string StoreGeneration::legacySourceIdentity() const
{
    return computeLegacySourceIdentity(m_profile);
}

bool StoreGeneration::matchesLegacySourceIdentity(std::string_view expected) const
{
    if (expected.empty()) return false;
    const auto inspected = inspectLegacyAdoption(m_profile, !m_selected);
    if (inspected.adoption.settled) return expected == inspected.adoption.sourceIdentity;
    if (expected == computeLegacySourceIdentity(m_profile)) return true;
    const auto legacyCurrent = computeLegacySourceIdentityLegacy(m_profile, std::nullopt, 0);
    if (legacyCurrent.has_value() && expected == *legacyCurrent) return true;
    if (inspected.adoption.legacyAnonymousDev.has_value()) {
        const auto legacyReboot = computeLegacySourceIdentityLegacy(
            m_profile, inspected.adoption.legacyAnonymousDev, inspected.adoption.fsid);
        if (legacyReboot.has_value() && expected == *legacyReboot) return true;
    }
    return false;
}

namespace {

struct DirectoryLease {
    explicit DirectoryLease(const std::string &directory)
        : fd(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {}
    ~DirectoryLease() { if (fd >= 0) ::close(fd); }
    DirectoryLease(const DirectoryLease &) = delete;
    DirectoryLease &operator=(const DirectoryLease &) = delete;
    bool lock(int mode) const { return ::flock(fd, mode | LOCK_NB) == 0; }
    const int fd;
};

// The files are the profile's own, as the storage check asks before SQLite may
// open them: no link of any kind, and nothing outside the profile.
bool ownStores(const AppPaths::Profile &profile, const std::vector<std::string> &stores)
{
    try {
        if (profile.root.empty()) StorePaths::ordinaryDataRoot(profile);
        else validateDarkProfile(profile, {});
        for (const auto &store : stores) {
            const auto directory = std::filesystem::path(store).parent_path();
            StorePaths::checkDatabase(store, StorePaths::resolvedPath(directory.native()), true);
            for (const auto *suffix : {"", "-journal"}) {
                struct stat info{};
                if (::lstat((store + suffix).c_str(), &info) != 0 || info.st_uid != ::geteuid()) return false;
            }
        }
        return true;
    } catch (const StoreGeneration::Refusal &) {
        return false;
    }
}

// SQLite makes a new file with a rollback journal before it switches to its
// write-ahead log. A player stopped then leaves a journal beside the settings,
// state or delivery file of a new library, which the storage check refuses.
void finishFirstStores(const AppPaths::Profile &profile)
{
    std::vector<std::string> unfinished{child(profile.data, libraryName), child(profile.state, settingsName),
        child(profile.state, "scrobble-delivery.sqlite")};
    std::erase_if(unfinished, [](const std::string &path) { return !entryPresent(path + "-journal"); });
    if (unfinished.empty() || !muzaiten::domain::HistoryPath::createdNew(profile)) return;
    const DirectoryLease lease(profile.state);
    if (!lease.lock(LOCK_EX)) return; // Its owner is still writing.
    if (!ownStores(profile, unfinished)) return; // The storage check refuses them.
    for (const auto &path : unfinished) {
        sqlite3 *store = nullptr;
        // This rolls an unfinished transaction back, then removes the journal.
        if (sqlite3_open_v2(path.c_str(), &store, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW, nullptr) == SQLITE_OK)
            (void)sqlite3_exec(store, "SELECT count(*) FROM sqlite_schema; PRAGMA journal_mode = WAL", nullptr, nullptr, nullptr);
        sqlite3_close(store);
    }
}

} // namespace

bool StoreGeneration::coreRequested()
{
    return storeRequest() == "core";
}

void StoreGeneration::checkCoreStart(const AppPaths::Profile &profile)
{
    const auto generations = child(profile.data, "generations");
    if (entryPresent(child(generations, selectedGenerationName))) return;
    if (const auto stage = muzaiten::domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile); !stage)
        throw Refusal(profile.installationPath(), stage.error().detail);
    if (profile.root.empty()) StorePaths::ordinaryDataRoot(profile);
    else validateDarkProfile(profile, {});
    for (const auto &directory : {profile.data, profile.state, generations}) refuseEntries(directory, {}, {});
}

bool StoreGeneration::holdsOlderStores(const AppPaths::Profile &profile)
{
    if (entryPresent(child(child(profile.data, "generations"), selectedGenerationName))) return false;
    return std::ranges::any_of(std::array{child(profile.data, libraryName), child(profile.data, playlistsName),
        child(profile.data, historyName), child(profile.state, settingsName)}, entryPresent);
}

bool StoreGeneration::olderLibraryOpens(const AppPaths::Profile &profile)
{
    try {
        if (!entryPresent(child(profile.data, libraryName))) return false;
        // A library without an adoption keeps settings of its own in that file.
        refuseLostSelection(profile);
        if (const auto restored = muzaiten::domain::HistoryPath::readFreshRestoreReceipt(profile);
            restored || restored.error().code != muzaiten::domain::CoreErrorCode::Unopened) return false;
        return inspectLegacyAdoption(profile, true).status != LegacyAdoption::Interrupted;
    } catch (const Refusal &) {
        return false;
    }
}

void StoreGeneration::createIfRequested()
{
    using namespace std::chrono_literals;
    const auto profile = AppPaths::resolveProfile();
    finishFirstStores(profile);
    if (storeRequest() != "core") return;
    const auto selected = child(child(profile.data, "generations"), selectedGenerationName);
    // A selection is published before its player makes the first of these files,
    // so another start made them when there is a selection now.
    const auto refuseUnlessPublished = [&] {
        try {
            refuseExistingLibrary(profile);
        } catch (const Refusal &) {
            if (!entryPresent(selected)) throw;
        }
    };
    if (!entryPresent(selected)) {
        checkCoreStart(profile);
        refuseUnlessPublished();
    }
    const auto state = AppPaths::stateDir(profile, true);
    const DirectoryLease lease(state);
    if (lease.fd < 0) throw Refusal(state, "Cannot open the state directory");
    // Another start may be creating the library, or may just have published it.
    for (const auto deadline = std::chrono::steady_clock::now() + 10s;;) {
        const bool present = entryPresent(selected);
        if (!present) refuseUnlessPublished();
        if (lease.lock(present ? LOCK_SH : LOCK_EX)) {
            if (present) return;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            throw Refusal(state, "Another Muzaiten process is using this profile");
        std::this_thread::sleep_for(50ms);
    }
    if (entryPresent(selected)) return;
    refuseExistingLibrary(profile);
    (void)AppPaths::dataDir(profile, true);
    if (const auto created = muzaiten::domain::createNewInstallation(profile); !created)
        throw Refusal(profile.installationPath(), created.error().detail);
}

StoreGeneration StoreGeneration::select()
{
    return select({}, DomainSelection::Enabled);
}

StoreGeneration StoreGeneration::select(const std::vector<std::string> &explicitStorePaths, DomainSelection domain)
{
    auto profile = AppPaths::resolveProfile();
    using namespace muzaiten::domain;
    if (const auto stageCheck = HistoryPath::checkNotUnpublishedFreshRestoreStage(profile); !stageCheck)
        throw Refusal(profile.root.empty() ? profile.data : profile.root, stageCheck.error().detail);
    for (const auto &explicitPath : explicitStorePaths) {
        if (explicitPath.empty()) continue;
        AppPaths::Profile explicitProfile;
        explicitProfile.data = explicitPath;
        if (const auto stageCheck = HistoryPath::checkNotUnpublishedFreshRestoreStage(explicitProfile); !stageCheck)
            throw Refusal(explicitPath, stageCheck.error().detail);
    }
    auto request = storeRequest();
    const bool ordinary = profile.root.empty();
    const auto parent = child(profile.data, "generations");
    // The profile lease keeps the selection and the receipts steady from here to the return.
    std::shared_ptr<LegacySource::ProfileLease> selectorLease;
    if (request == "core" && domain != DomainSelection::LegacyBridge)
        selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
    if (request == "core") {
        request = "selected";
        if (!entryPresent(child(parent, selectedGenerationName))) {
            const bool adopted = entryPresent(child(parent, legacyAdoptionName));
            if (!adopted && !holdsOlderStores(profile))
                throw Refusal(profile.installationPath(),
                    "This profile has no Core library yet. Start Muzaiten once to create it.");
            // An older library stays in use until a start of the player upgrades it.
            refuseLostSelection(profile);
            if (!adopted) refuseUnselectedPair(parent);
            request = "legacy";
        }
    }
    std::optional<InspectedLegacyAdoption> inspected;
    const auto checkInterrupted = [&](bool opensLegacyStores) {
        inspected = inspectLegacyAdoption(profile, opensLegacyStores);
        if (inspected->status == LegacyAdoption::Interrupted)
            throw Refusal(parent, "Finish the interrupted legacy adoption before opening the library");
    };
    if (domain != DomainSelection::LegacyBridge) {
        if (ordinary && request.empty()) {
            // Hold the source lease while choosing and using either side of the switch.
            selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            if (entryPresent(child(parent, selectedGenerationName))) {
                request = "selected";
            } else {
                checkInterrupted(true);
                refuseLostSelection(profile);
            }
        } else if (request.empty() || request == "legacy") {
            if (!selectorLease) selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            checkInterrupted(true);
        }
    }
    if (!request.empty() && request != "legacy") {
        const bool hasAdoption = entryPresent(child(parent, legacyAdoptionName));
        const bool hasSelected = entryPresent(child(parent, selectedGenerationName));
        if (ordinary && (hasAdoption || hasSelected)) {
            StorePaths::ordinaryDataRoot(profile);
        } else {
            validateDarkProfile(profile, explicitStorePaths);
        }
        if (domain != DomainSelection::LegacyBridge) {
            if (!selectorLease) selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            checkInterrupted(false);
        }
        if (domain != DomainSelection::Unavailable) {
            std::optional<GenerationId> id;
            const bool pointer = request == "selected";
            if (!selectorLease) selectorLease = std::make_shared<LegacySource::ProfileLease>(StoreGeneration(profile), false);
            if (pointer) {
                auto selected = HistoryPath::readSelectedGeneration(profile);
                if (!selected) throw Refusal(profile.installationPath(), selected.error().detail);
                if (!hasAdoption) {
                    if (const auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                        throw Refusal(child(parent, selectedGenerationName), valid.error().detail);
                }
                id = std::move(selected->generation);
            } else if (auto parsed = GenerationId::parse(request)) {
                if (ordinary && !hasAdoption) {
                    auto selected = HistoryPath::readSelectedGeneration(profile);
                    if (!selected) throw Refusal(profile.installationPath(), selected.error().detail);
                    if (const auto valid = HistoryPath::validateNonLegacySelection(profile, *selected); !valid)
                        throw Refusal(child(parent, selectedGenerationName), valid.error().detail);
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
                            "Store generation '" + request + "' is not in the selected lineage");
                }
                id = std::move(*parsed);
            }
            if (id) {
                auto path = HistoryPath::checked(profile, *id);
                if (!path) throw Refusal(profile.installationPath(), path.error().detail);
                if (const auto stageCheck = HistoryPath::checkNotUnpublishedRestoreStage(profile, *id); !stageCheck)
                    throw Refusal(child(parent, ".muzaiten-restore.owner"), stageCheck.error().detail);
                if (path->storesExist()) {
                    const std::string &genName = id->text();
                    StorePaths::contained(joinPath(profile.cache, "search-index-" + genName + ".cache"),
                                          ordinary ? StorePaths::resolvedPath(profile.cache) : StorePaths::isolatedRoot(profile));
                    StoreGeneration selection(std::move(profile));
                    const auto anchor = inspected ? adoptionAnchor(selection.m_profile, *inspected, genName)
                                                  : legacyAdoptionAnchor(selection.m_profile, genName);
                    if (!anchor.empty()) selection.m_bridgeRuntime = bridgeProfile(selection.m_profile, anchor);
                    if (ordinary) {
                        for (const auto &file : explicitStorePaths) {
                            if (file.empty()) continue;
                            if (file != selection.features(false) && file != selection.library(false).path() &&
                                file != selection.settings(false).path())
                                throw Refusal(file, anchor.empty()
                                    ? "Explicit database path differs from the selected installation"
                                    : "Explicit database path differs from the adopted installation");
                            const auto fileDir = StorePaths::absolute(file).parent_path();
                            StorePaths::checkDatabase(file, fileDir, true);
                        }
                    }
                    selection.m_selected = std::make_shared<const HistoryPath>(std::move(*path));
                    selection.m_selectorLease = std::move(selectorLease);
                    return selection;
                }
                if (pointer)
                    throw Refusal(profile.installationPath(),
                        "Selected store generation '" + id->text() + "' does not exist");
            }
        }
        throw Refusal(profile.installationPath(),
            "Store generation '" + request + "' is unavailable in this build");
    }
    StoreGeneration legacy(std::move(profile));
    legacy.m_selectorLease = std::move(selectorLease);
    return legacy;
}

StoreGeneration StoreGeneration::process(const std::vector<std::string> &explicitStorePaths, DomainSelection domain)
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
        if (selection->legacyBridge() && selection->profile().root.empty()) {
            paths.config = selection->profile().config;
            paths.configExplicit = selection->profile().configExplicit;
            paths.cache = selection->profile().cache;
            paths.cacheExplicit = selection->profile().cacheExplicit;
            paths.cacheUsesConfig = selection->profile().cacheUsesConfig;
        }
        AppPaths::useProcessProfile(paths);
        return true;
    }();
    (void)bound;
    return *selection;
}

void StoreGeneration::checkAdoptionProfile() const
{
    if (!m_profile.root.empty()) {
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
    } else if (active.root.empty()) {
        (void)StorePaths::ordinaryDataRoot(active);
        root = StorePaths::resolvedPath(state);
        if (StorePaths::absolute(state) != root)
            throw Refusal(state, "Store path uses an alias");
    } else {
        root = StorePaths::isolatedRoot(active);
    }
    StorePaths::contained(state, root);
    const auto path = child(state, "scrobble-delivery.sqlite");
    StorePaths::checkDatabase(path, root, true);
    const auto privateMode = [](const std::string &p) {
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) return errno == ENOENT;
        return (st.st_mode & 0077) == 0;
    };
    const std::filesystem::path stateFs(state);
    if (!muzaiten::native::ensureDir(stateFs) || ::chmod(stateFs.c_str(), 0700) != 0)
        throw Refusal(state, "Scrobble delivery requires a private state directory");
    for (const char *suffix : {"", "-wal", "-shm", "-journal"}) {
        if (!privateMode(path + suffix))
            throw Refusal(path, "Scrobble delivery database permissions are not private");
    }
    return StoreFile(path);
}

std::string StoreGeneration::features(bool create) const
{
    return child(AppPaths::dataDir(m_profile, create), featuresName);
}

void StoreGeneration::checkFeaturesFile(const std::string &path, const std::vector<std::string> &inputs) const
{
    std::vector<std::string> others{library(false).path(), playlists(false).path(), history(false).path(),
                                    settings(false).path(), child(AppPaths::dataDir(m_profile, false), libraryName),
                                    child(AppPaths::stateDir(m_profile, false), settingsName)};
    if (m_selected) {
        others.push_back(m_selected->corePath().filePath());
        others.push_back(m_selected->filePath());
    }
    others.insert(others.end(), inputs.begin(), inputs.end());
    const auto named = StorePaths::absolute(path);
    for (const auto &other : others) {
        std::error_code ec;
        if (named == StorePaths::absolute(other) || std::filesystem::equivalent(path, other, ec))
            throw Refusal(path, "This file is another store of the library, not a feature store");
    }
}

std::string StoreGeneration::artwork(bool create) const
{
    return child(AppPaths::cacheDir(m_profile, create), artworkName);
}
