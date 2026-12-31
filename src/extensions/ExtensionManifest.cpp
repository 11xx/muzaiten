#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace {
struct CachedFileDigest {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    timespec mtim{};
    timespec ctim{};
    std::int64_t recordedWallNs = 0;
    std::array<std::uint8_t, 32> sha256{};
};

std::int64_t realtimeNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t timespecToNs(const timespec &ts)
{
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + static_cast<std::int64_t>(ts.tv_nsec);
}

bool statMatches(const CachedFileDigest &entry, const struct stat &st)
{
    // Guard against coarse filesystem timestamp collisions on rapid in-place writes.
    constexpr std::int64_t kRacyThresholdNs = 20LL * 1000 * 1000;
    const std::int64_t latestTouchNs = std::max(timespecToNs(st.st_mtim), timespecToNs(st.st_ctim));
    if (entry.recordedWallNs - latestTouchNs < kRacyThresholdNs) return false;
    return entry.dev == st.st_dev && entry.ino == st.st_ino && entry.size == st.st_size
        && entry.mtim.tv_sec == st.st_mtim.tv_sec && entry.mtim.tv_nsec == st.st_mtim.tv_nsec
        && entry.ctim.tv_sec == st.st_ctim.tv_sec && entry.ctim.tv_nsec == st.st_ctim.tv_nsec;
}

bool isLowerAlnumChar(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool matchesIdPattern(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64 || !isLowerAlnumChar(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isLowerAlnumChar(c) && c != '.' && c != '-') return false;
    }
    return true;
}

bool matchesServicePattern(std::string_view s) noexcept
{
    if (s.empty() || !isLowerAlnumChar(s[0])) return false;
    bool prevSep = false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '.' || c == '-') {
            if (prevSep) return false;
            prevSep = true;
        } else if (isLowerAlnumChar(c)) {
            prevSep = false;
        } else {
            return false;
        }
    }
    return !prevSep;
}

bool matchesItemPattern(std::string_view s) noexcept
{
    if (s.empty() || !(s[0] >= 'a' && s[0] <= 'z')) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isLowerAlnumChar(c) && c != '-') return false;
    }
    return true;
}

bool containsStr(const std::vector<std::string> &vec, std::string_view value)
{
    return std::ranges::find(vec, value) != vec.end();
}

bool cachedFileSha256(const std::string &canonicalPath, std::array<std::uint8_t, 32> &outDigest,
                      std::int64_t maxBytes = 256LL << 20)
{
    struct stat st{};
    if (::stat(canonicalPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;

    static std::mutex cacheMutex;
    static std::unordered_map<std::string, CachedFileDigest> cache;
    static std::deque<std::string> order;
    {
        std::scoped_lock lock(cacheMutex);
        if (const auto it = cache.find(canonicalPath); it != cache.end() && statMatches(it->second, st)) {
            outDigest = it->second.sha256;
            return true;
        }
    }

    const int fd = ::open(canonicalPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat before{}, after{};
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 || before.st_size > maxBytes) {
        ::close(fd);
        return false;
    }
    muzaiten::native::Sha256Hasher hash;
    std::array<char, 65536> buf{};
    std::int64_t total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        if (n == 0) break;
        total += n;
        if (total > maxBytes) {
            ::close(fd);
            return false;
        }
        hash.update(std::string_view(buf.data(), static_cast<size_t>(n)));
    }
    const bool stable = ::fstat(fd, &after) == 0 && before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_size == after.st_size && before.st_mtim.tv_sec == after.st_mtim.tv_sec
        && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec && before.st_ctim.tv_sec == after.st_ctim.tv_sec
        && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    ::close(fd);
    outDigest = hash.finalizeBytes();
    if (stable) {
        const std::int64_t nowNs = realtimeNowNs();
        std::scoped_lock lock(cacheMutex);
        if (!cache.contains(canonicalPath)) {
            if (order.size() >= 512) {
                cache.erase(order.front());
                order.pop_front();
            }
            order.push_back(canonicalPath);
        }
        cache[canonicalPath] = CachedFileDigest{
            after.st_dev, after.st_ino, after.st_size, after.st_mtim, after.st_ctim, nowNs, outDigest
        };
    }
    return true;
}
} // namespace

namespace ExtensionManifestReader {
static ExtensionManifest read(const std::string &path, const std::string &dataRoot, bool verifyExecutable)
{
    ExtensionManifest result;
    std::error_code absEc;
    const std::filesystem::path rawFsPath(path);
    const std::filesystem::path absFsPath = std::filesystem::absolute(rawFsPath, absEc);
    const std::filesystem::path manifestFsPath = absEc ? rawFsPath : absFsPath.lexically_normal();
    result.path = manifestFsPath.string();
    const std::string fileName = manifestFsPath.filename().string();
    constexpr std::string_view kSuffix = ".extension.json";
    result.status.id = fileName.size() >= kSuffix.size()
        ? fileName.substr(0, fileName.size() - kSuffix.size())
        : std::string{};
    result.status.name = result.status.id;
    result.status.state = ExtensionStatus::State::Refused;
    auto fail = [&](const std::string &message) {
        result.status.message = message;
        result.status.lastError = message;
        return result;
    };
    const auto fileContent = muzaiten::native::readFileText(rawFsPath, 1024 * 1024);
    if (!fileContent)
        return fail("Cannot read extension manifest within size limit");
    if (!muzaiten::native::isValidUtf8(*fileContent)) return fail("Invalid extension manifest UTF-8");
    using muzaiten::native::Json;
    const auto parsedDoc = muzaiten::native::parseJson(*fileContent);
    if (!parsedDoc || !parsedDoc->is_object())
        return fail("Invalid extension manifest JSON");
    const Json &object = *parsedDoc;
    const std::string id = muzaiten::native::getString(object, "id");
    if (!matchesIdPattern(id)) return fail("Invalid extension identifier");
    result.status.id = id;
    if (const Json *mv = muzaiten::native::findField(object, "manifest_version");
        mv == nullptr || !mv->is_number() || muzaiten::native::getInt(*mv) != 1)
        return fail("Unsupported extension manifest version");
    const Json *versionsPtr = muzaiten::native::getArray(object, "protocol_versions");
    if (versionsPtr == nullptr || versionsPtr->empty() || versionsPtr->size() > 16)
        return fail("Invalid extension protocol versions");
    std::vector<std::string> protocols;
    std::unordered_set<int> seenProtocolVersions;
    for (const Json &value : *versionsPtr) {
        const auto versionOpt = muzaiten::native::getInt(value);
        if (!versionOpt.has_value() || *versionOpt < 1 || *versionOpt > 65535
            || seenProtocolVersions.contains(*versionOpt))
            return fail("Invalid or duplicate extension protocol version");
        seenProtocolVersions.insert(*versionOpt);
        result.protocolVersions.push_back(*versionOpt);
        protocols.push_back("protocol-" + std::to_string(*versionOpt));
    }

    std::unordered_set<std::string> declaredFeatures;
    std::vector<std::string> missing;
    for (const char *key : {"requires_features", "optional_features"}) {
        const Json *field = muzaiten::native::findField(object, key);
        if (field == nullptr) continue;
        if (!field->is_array() || field->size() > 64)
            return fail("Invalid extension host feature list");
        for (const Json &value : *field) {
            const std::string name = muzaiten::native::getString(value).value_or(std::string{});
            if (!matchesIdPattern(name) || declaredFeatures.contains(name))
                return fail("Invalid or duplicate extension host feature");
            declaredFeatures.insert(name);
            if (containsStr(ExtensionProtocol::features, name))
                result.negotiatedFeatures.push_back(name);
            else if (std::string_view(key) == "requires_features") {
                const std::string diagnostic = containsStr(ExtensionProtocol::unavailableFeatures, name)
                    ? name : std::string("unknown-feature");
                if (!containsStr(missing, diagnostic)) missing.push_back(diagnostic);
            }
        }
    }
    const bool commonProtocol = std::ranges::any_of(ExtensionProtocol::versions,
        [&](const Json &version) {
            const auto v = muzaiten::native::getInt(version);
            return v.has_value() && seenProtocolVersions.contains(*v);
        });
    if (!commonProtocol || !missing.empty()) {
        auto &status = result.status;
        status.name = id;
        status.state = ExtensionStatus::State::NeedsUpdate;
        status.lastError = commonProtocol ? "missing_host_feature" : "unsupported_protocol";
        if (commonProtocol) {
            status.missingRequirements = missing;
        } else {
            status.missingRequirements = protocols;
            status.missingRequirements.insert(status.missingRequirements.end(), missing.begin(), missing.end());
        }
        return result;
    }
    for (const char *key : {"args", "capabilities", "optional_capabilities", "actions"}) {
        if (const Json *v = muzaiten::native::findField(object, key); v != nullptr && !v->is_array())
            return fail("Extension manifest lists must be arrays");
    }
    result.status.name = muzaiten::native::getString(object, "name");
    result.status.version = muzaiten::native::getString(object, "version");
    result.status.publisher = muzaiten::native::getString(object, "publisher");
    if (result.status.name.empty() || muzaiten::native::countUtf8CodePoints(result.status.name) > 80
        || result.status.version.empty() || muzaiten::native::countUtf8CodePoints(result.status.version) > 80
        || muzaiten::native::countUtf8CodePoints(result.status.publisher) > 256)
        return fail("Invalid extension name, version or publisher");
    if (const Json *recLabelVal = muzaiten::native::findField(object, "recommendation_label"); recLabelVal != nullptr) {
        if (!recLabelVal->is_string())
            return fail("Extension recommendation_label must be a string");
        const std::string &rawLabel = recLabelVal->get_ref<const std::string &>();
        const std::string trimmedLabel = muzaiten::native::trimUnicode(rawLabel);
        const auto hasForbiddenChar = [](std::string_view text) {
            if (!muzaiten::native::isValidUtf8(text) || text.find('\0') != std::string_view::npos) return true;
            std::size_t offset = 0;
            char32_t cp = 0;
            while (offset < text.size()) {
                offset += muzaiten::native::decodeUtf8(text, offset, cp);
                if (cp == 0 || cp == '\t' || cp == '\r' || cp == '\n'
                    || cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu)
                    || cp == 0x2028u || cp == 0x2029u
                    || cp == 0x061Cu || cp == 0x200Eu || cp == 0x200Fu
                    || (cp >= 0x202Au && cp <= 0x202Eu) || (cp >= 0x2066u && cp <= 0x2069u)) {
                    return true;
                }
            }
            return false;
        };
        if (trimmedLabel.empty() || muzaiten::native::countUtf8CodePoints(trimmedLabel) > 48
            || trimmedLabel.size() > 80 || hasForbiddenChar(rawLabel))
            return fail("Invalid extension recommendation_label");
        result.status.recommendationLabel = trimmedLabel;
    }
    const std::string executable = muzaiten::native::getString(object, "executable");
    const std::filesystem::path manifestParentDir = manifestFsPath.parent_path();
    const std::filesystem::path execCandidate = executable.empty()
        ? std::filesystem::path{}
        : (std::filesystem::path(executable).is_absolute()
               ? std::filesystem::path(executable)
               : (manifestParentDir / executable));
    struct stat execStat{};
    std::error_code execCanonEc;
    const auto canonicalExec = execCandidate.empty()
        ? std::filesystem::path{}
        : std::filesystem::canonical(execCandidate, execCanonEc);
    if (executable.empty() || execCanonEc
        || ::stat(canonicalExec.c_str(), &execStat) != 0
        || !S_ISREG(execStat.st_mode)
        || ::access(canonicalExec.c_str(), X_OK) != 0
        || (execStat.st_mode & S_IWOTH) != 0)
        return fail("Extension executable must be a non-world-writable executable file");
    result.status.executable = canonicalExec.string();
    const Json args = muzaiten::native::getArrayOrEmpty(object, "args");
    if (args.size() > 64) return fail("Too many extension arguments");
    for (const Json &arg : args) {
        if (!arg.is_string()) return fail("Invalid extension argument");
        const std::string &s = arg.get_ref<const std::string &>();
        if (muzaiten::native::countUtf8CodePoints(s) > 4096 || s.find('\0') != std::string::npos)
            return fail("Invalid extension argument");
        result.arguments.push_back(s);
    }
    const std::vector<std::string> supported{"actions", "media.resolve",
        "playback.report", "connections", "work.status",
        "auth.interaction", ExtensionCatalogue::capability, ExtensionArtwork::capability,
        "lease", "library.read", "library.command",
        "playlists.write", "radio"};
    const std::vector<std::string> optionalOnly{ExtensionSecrets::capability, "library.files"};
    std::unordered_set<std::string> declared;
    for (const char *key : {"capabilities", "optional_capabilities"}) {
        const bool required = std::string_view(key) == "capabilities";
        const Json list = muzaiten::native::getArrayOrEmpty(object, key);
        if (list.size() > 64) return fail("Too many extension capabilities");
        for (const Json &capability : list) {
            const std::string token = muzaiten::native::getString(capability).value_or(std::string{});
            if (!matchesIdPattern(token) || declared.contains(token))
                return fail("Invalid or duplicate extension capability");
            declared.insert(token);
            if (required) {
                result.status.capabilities.push_back(token);
                if (!containsStr(supported, token)) return fail("Unsupported required extension capability");
            } else {
                result.status.optionalCapabilities.push_back(token);
                if (containsStr(supported, token) || containsStr(optionalOnly, token))
                    result.status.availableOptional.push_back(token);
            }
        }
    }
    const Json *slotsValue = muzaiten::native::findField(object, "secret_slots");
    if (containsStr(result.status.optionalCapabilities, ExtensionSecrets::capability)) {
        const Json registered = (slotsValue != nullptr && slotsValue->is_array()) ? *slotsValue : Json::array();
        if (!declared.contains("connections") || registered.empty() || registered.size() > 16)
            return fail("Extension secrets require connections and one to sixteen registered slots");
        for (const Json &value : registered) {
            const std::string slot = muzaiten::native::getString(value).value_or(std::string{});
            if (!matchesIdPattern(slot) || containsStr(result.secretSlots, slot))
                return fail("Invalid or duplicate secret slot");
            result.secretSlots.push_back(slot);
        }
    } else if (slotsValue != nullptr) {
        return fail("Secret slots require the optional secrets capability");
    }
    std::unordered_set<std::string> actionIds;
    const Json actions = muzaiten::native::getArrayOrEmpty(object, "actions");
    if (actions.size() > 100) return fail("Too many extension actions");
    for (const Json &action : actions) {
        ExtensionAction a{muzaiten::native::getString(action, "id"),
                          muzaiten::native::getString(action, "label"),
                          muzaiten::native::getString(action, "placement"),
                          muzaiten::native::getString(action, "input")};
        if (!declared.contains("actions")
            || !matchesIdPattern(a.id) || actionIds.contains(a.id)
            || a.label.empty() || muzaiten::native::countUtf8CodePoints(a.label) > 80
            || a.label.find('\n') != std::string::npos
            || (a.placement != "extensions-menu" && a.placement != "catalogue")
            || (a.input != "none" && a.input != "text"))
            return fail("Invalid extension action");
        if (const Json *catalogue = muzaiten::native::findField(action, "catalogue"); catalogue != nullptr) {
            a.catalogue = ExtensionCatalogue::Wire::invocation(*catalogue);
            if (!declared.contains(ExtensionCatalogue::capability) || !a.catalogue)
                return fail("Invalid native catalogue action declaration");
        }
        actionIds.insert(a.id);
        result.status.actions.push_back(std::move(a));
    }
    const Json *destinations = muzaiten::native::findField(object, "destinations");
    if (declared.contains(ExtensionCatalogue::capability)) {
        const Json rows = (destinations != nullptr && destinations->is_array()) ? *destinations : Json::array();
        if (destinations == nullptr)
            result.status.destinations.push_back({"library", "Catalogue"});
        else if (!destinations->is_array() || rows.empty() || rows.size() > 16)
            return fail("Catalogue requires one to sixteen destinations");
        std::unordered_set<std::string> ids;
        for (const Json &entry : rows) {
            const auto destinationId = muzaiten::native::getString(entry, "id");
            const auto label = muzaiten::native::getString(entry, "label");
            const auto hasBadLabelChar = [](std::string_view text) {
                if (!muzaiten::native::isValidUtf8(text)) return true;
                std::size_t offset = 0;
                char32_t cp = 0;
                while (offset < text.size()) {
                    offset += muzaiten::native::decodeUtf8(text, offset, cp);
                    if (cp <= 0x1Fu || (cp >= 0x7Fu && cp <= 0x9Fu) || cp == 0x2028u || cp == 0x2029u) {
                        return true;
                    }
                }
                return false;
            };
            if (!entry.is_object() || entry.size() != 2 || !matchesIdPattern(destinationId) || ids.contains(destinationId)
                || muzaiten::native::trimUnicode(label).empty()
                || muzaiten::native::countUtf8CodePoints(label) > 80
                || hasBadLabelChar(label))
                return fail("Invalid or duplicate catalogue destination");
            ids.insert(destinationId);
            result.status.destinations.push_back({destinationId, label});
        }
    } else if (destinations != nullptr) {
        return fail("Catalogue destinations require the catalogue capability");
    }
    const Json *servicesValue = muzaiten::native::findField(object, "services");
    if (servicesValue != nullptr) {
        if (!servicesValue->is_array() || servicesValue->empty() || servicesValue->size() > 16)
            return fail("Extension manifest services must contain one to sixteen service tokens");
        std::unordered_set<std::string> seenServices;
        for (const Json &row : *servicesValue) {
            if (!row.is_string())
                return fail("Invalid or duplicate extension service token");
            const std::string &token = row.get_ref<const std::string &>();
            if (token.size() > 64 || token.find('\0') != std::string::npos
                || !matchesServicePattern(token) || seenServices.contains(token))
                return fail("Invalid or duplicate extension service token");
            seenServices.insert(token);
            result.status.services.push_back(token);
        }
    }
    const Json *capacityValue = muzaiten::native::findField(object, "streaming_capacity");
    if (capacityValue != nullptr) {
        if (!declared.contains("media.resolve") || !capacityValue->is_object())
            return fail("Streaming capacity requires media.resolve and an object");
        const Json &capacity = *capacityValue;
        if (capacity.size() < 3 || capacity.size() > 4)
            return fail("Invalid streaming capacity fields");
        const auto readInteger = [&](std::string_view key, int min, int max, int &out) {
            const Json *value = muzaiten::native::findField(capacity, key);
            if (value == nullptr || !value->is_number()) return false;
            const auto n = muzaiten::native::getInt64(*value);
            if (!n.has_value() || *n < min || *n > max) return false;
            out = static_cast<int>(*n);
            return true;
        };
        auto &caps = result.status.streamingCapacity;
        if (!readInteger("peak_live_leases", 1, 32, caps.peakLiveLeases)
            || !readInteger("concurrent_reads", 1, 16, caps.concurrentReads)
            || !readInteger("min_speculative_resolve_interval_ms", 0, 60000,
                            caps.minSpeculativeResolveIntervalMs))
            return fail("Invalid streaming capacity limit");
        if (capacity.contains("max_prefetch_depth")
            && !readInteger("max_prefetch_depth", 1, 3, caps.maxPrefetchDepth))
            return fail("Invalid maximum prefetch depth");
        for (auto it = capacity.begin(); it != capacity.end(); ++it) {
            if (it.key() != "peak_live_leases"
                && it.key() != "concurrent_reads"
                && it.key() != "min_speculative_resolve_interval_ms"
                && it.key() != "max_prefetch_depth")
                return fail("Unknown streaming capacity field");
        }
        caps.declared = true;
        if (!object.contains("requires_features") && !object.contains("optional_features")
            && capacity.contains("max_prefetch_depth"))
            result.negotiatedFeatures.push_back(ExtensionProtocol::prefetch);
    }
    const Json *serviceItemsValue = muzaiten::native::findField(object, "service_items");
    if (serviceItemsValue != nullptr) {
        if (result.status.services.empty())
            return fail("Extension service_items require declared services");
        if (!serviceItemsValue->is_object())
            return fail("Extension manifest service_items must be an object");
        const std::unordered_set<std::string_view> validSubjectKinds{
            "track", "recording", "release", "release_group", "artist", "work", "playlist", "genre", "link"
        };
        const auto wellKnownSubjectForItem = [](std::string_view item) -> std::string_view {
            if (item == "track") return "track";
            if (item == "recording") return "recording";
            if (item == "album" || item == "release") return "release";
            if (item == "release-group") return "release_group";
            if (item == "artist") return "artist";
            if (item == "work") return "work";
            if (item == "playlist") return "playlist";
            if (item == "genre") return "genre";
            if (item == "link") return "link";
            return {};
        };
        const Json &itemsObj = *serviceItemsValue;
        std::vector<std::string> subjectKeys;
        subjectKeys.reserve(itemsObj.size());
        for (auto it = itemsObj.begin(); it != itemsObj.end(); ++it) {
            subjectKeys.push_back(it.key());
        }
        std::ranges::sort(subjectKeys);
        bool hasRecording = false;
        bool hasTrack = false;
        int explicitPlayableCount = 0;
        for (const std::string &subjectKey : subjectKeys) {
            if (!validSubjectKinds.contains(subjectKey))
                return fail("Invalid subject kind in extension service_items");
            const Json *entryValue = muzaiten::native::findField(itemsObj, subjectKey);
            if (entryValue == nullptr || !entryValue->is_object())
                return fail("Invalid extension service_items entry");
            const Json &entryObj = *entryValue;
            for (auto it = entryObj.begin(); it != entryObj.end(); ++it) {
                if (it.key() != "item" && it.key() != "service" && it.key() != "playable")
                    return fail("Unknown field in extension service_items entry");
            }
            const Json *itemValue = muzaiten::native::findField(entryObj, "item");
            if (itemValue == nullptr || !itemValue->is_string())
                return fail("Invalid item token in extension service_items");
            const std::string &itemToken = itemValue->get_ref<const std::string &>();
            if (itemToken.size() > 64 || itemToken.find('\0') != std::string::npos
                || !matchesItemPattern(itemToken))
                return fail("Invalid item token in extension service_items");
            const std::string_view wellKnown = wellKnownSubjectForItem(itemToken);
            if (!wellKnown.empty() && wellKnown != subjectKey)
                return fail("Incompatible item token for subject kind in extension service_items");
            std::string serviceToken = result.status.services.front();
            if (const Json *serviceVal = muzaiten::native::findField(entryObj, "service"); serviceVal != nullptr) {
                if (!serviceVal->is_string() || !containsStr(result.status.services, serviceVal->get_ref<const std::string &>()))
                    return fail("Extension service_items entry references an undeclared service");
                serviceToken = serviceVal->get_ref<const std::string &>();
            }
            std::optional<bool> playable;
            if (const Json *playableVal = muzaiten::native::findField(entryObj, "playable"); playableVal != nullptr) {
                if (!playableVal->is_boolean())
                    return fail("Extension service_items playable flag must be a boolean");
                if (subjectKey != "recording" && subjectKey != "track")
                    return fail("Only recording and track service_items may set playable");
                playable = playableVal->get<bool>();
            }
            if (subjectKey == "recording") {
                hasRecording = true;
                if (playable.value_or(false)) ++explicitPlayableCount;
            } else if (subjectKey == "track") {
                hasTrack = true;
                if (playable.value_or(false)) ++explicitPlayableCount;
            }
            result.status.serviceItems.push_back(ExtensionServiceItem{
                subjectKey, serviceToken, itemToken, playable});
        }
        if (hasRecording && hasTrack && explicitPlayableCount != 1)
            return fail("Extension service_items declaring both recording and track must mark exactly one as playable");
    }
    const Json *activationCheckValue = muzaiten::native::findField(object, "activation_check");
    if (activationCheckValue != nullptr) {
        if (!activationCheckValue->is_object())
            return fail("Extension manifest activation_check must be an object");
        const Json &checkObj = *activationCheckValue;
        for (auto it = checkObj.begin(); it != checkObj.end(); ++it) {
            if (it.key() != "mode" && it.key() != "args"
                && it.key() != "timeout_ms" && it.key() != "requires_network")
                return fail("Unknown field in extension activation_check");
        }
        const Json *modeVal = muzaiten::native::findField(checkObj, "mode");
        if (modeVal == nullptr || !modeVal->is_string() || modeVal->get_ref<const std::string &>() != "command")
            return fail("Unsupported extension activation_check mode");
        const Json *argsVal = muzaiten::native::findField(checkObj, "args");
        if (argsVal == nullptr || !argsVal->is_array() || argsVal->empty() || argsVal->size() > 16)
            return fail("Extension activation_check args must contain one to sixteen arguments");
        ExtensionActivationCheck check;
        for (const Json &argVal : *argsVal) {
            if (!argVal.is_string())
                return fail("Invalid extension activation_check argument");
            const std::string &text = argVal.get_ref<const std::string &>();
            if (text.empty() || text.size() > 256 || text.find('\0') != std::string::npos
                || text.find('\r') != std::string::npos || text.find('\n') != std::string::npos)
                return fail("Invalid extension activation_check argument");
            check.arguments.push_back(text);
        }
        if (const Json *timeoutVal = muzaiten::native::findField(checkObj, "timeout_ms"); timeoutVal != nullptr) {
            const auto ms = timeoutVal->is_number() ? muzaiten::native::getInt64(*timeoutVal) : std::nullopt;
            if (!ms.has_value() || *ms < 1000 || *ms > 20000)
                return fail("Extension activation_check timeout_ms must be an integer between 1000 and 20000");
            check.timeoutMs = static_cast<int>(*ms);
        }
        if (const Json *networkVal = muzaiten::native::findField(checkObj, "requires_network"); networkVal != nullptr) {
            if (!networkVal->is_boolean())
                return fail("Extension activation_check requires_network must be a boolean");
            check.requiresNetwork = networkVal->get<bool>();
        }
        check.declared = true;
        result.activationCheck = std::move(check);
    }
    if (const Json *settingsValue = muzaiten::native::findField(object, "settings"); settingsValue != nullptr) {
        if (settingsValue->is_null())
            return fail("Extension manifest settings must be an array");
        auto parsedSettings = ExtensionSettings::parseManifestSettings(*settingsValue);
        if (!parsedSettings) return fail(parsedSettings.error());
        result.status.settings = std::move(*parsedSettings);
    }
    if (verifyExecutable) {
        std::array<std::uint8_t, 32> binaryHash{};
        if (!cachedFileSha256(result.status.executable, binaryHash))
            return fail("Cannot fingerprint extension executable");
        muzaiten::native::Sha256Hasher hash;
        hash.update(std::string_view(*fileContent));
        hash.update(std::string_view("\0", 1));
        hash.update(std::string_view(result.status.executable));
        hash.update(std::string_view("\0", 1));
        hash.update(std::span<const std::uint8_t>(binaryHash));
        const auto isScriptOrCodeArg = [](const std::filesystem::path &canonicalPath, bool permissionMarksCode) {
            if (permissionMarksCode && ::access(canonicalPath.c_str(), X_OK) == 0) return true;
            std::string ext = canonicalPath.extension().string();
            if (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
            const std::string suffix = muzaiten::native::toLowerAscii(ext);
            static const std::unordered_set<std::string_view> codeSuffixes{
                "py", "pyw", "js", "mjs", "cjs", "ts", "mts", "cts",
                "sh", "bash", "zsh", "rb", "pl", "lua", "php", "jar", "wasm",
            };
            if (codeSuffixes.contains(suffix)) return true;
            const int fd = ::open(canonicalPath.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            char hdr[4]{};
            const ssize_t n = ::read(fd, hdr, sizeof hdr);
            ::close(fd);
            const std::string_view header(hdr, n > 0 ? static_cast<std::size_t>(n) : 0);
            return header.starts_with("#!") || (!permissionMarksCode && header == "\x7f" "ELF");
        };
        std::string hashedArg;
        const auto hashArgFile = [&](std::size_t index, const std::filesystem::path &file, bool permissionMarksCode) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec) || ec) return true;
            const auto canonicalArgFs = std::filesystem::canonical(file, ec);
            if (ec || canonicalArgFs.empty() || !isScriptOrCodeArg(canonicalArgFs, permissionMarksCode)) return true;
            const std::string canonicalArg = canonicalArgFs.string();
            if (canonicalArg == hashedArg) return true;
            std::array<std::uint8_t, 32> argHash{};
            if (!cachedFileSha256(canonicalArg, argHash)) return false;
            hash.update(std::string_view("\0arg\0", 5));
            const std::string idxStr = std::to_string(index);
            hash.update(idxStr);
            hash.update(std::string_view("\0", 1));
            hash.update(std::string_view(canonicalArg));
            hash.update(std::string_view("\0", 1));
            hash.update(std::span<const std::uint8_t>(argHash));
            hashedArg = canonicalArg;
            return true;
        };
        for (std::size_t i = 0; i < result.arguments.size(); ++i) {
            std::string_view arg = result.arguments[i];
            // Extensions write to files named by option values and in their data directory, and some
            // filesystems mark every file executable. Only the name or content marks code there.
            bool optionValue = i > 0 && result.arguments[i - 1].starts_with("--")
                && result.arguments[i - 1].find('=') == std::string::npos;
            if (arg.starts_with('-')) {
                const auto equals = arg.find('=');
                if (equals == std::string_view::npos) continue;
                arg.remove_prefix(equals + 1);
                optionValue = true;
            }
            if (arg.empty()) continue;
            const std::filesystem::path argPath(arg);
            // A relative name can mean a file shipped beside the manifest or, as the process
            // working directory, one in the data directory. A link between them names one file.
            hashedArg.clear();
            if (!hashArgFile(i, argPath.is_absolute() ? argPath : manifestParentDir / argPath, !optionValue)
                || (argPath.is_relative() && !dataRoot.empty()
                    && !hashArgFile(i, std::filesystem::path(dataRoot) / id / argPath, false)))
                return fail("Cannot fingerprint extension script argument");
        }
        result.fingerprint = hash.finalizeHex();
    }
    result.valid = true;
    result.status.state = ExtensionStatus::State::Disabled;
    return result;
}

ExtensionManifest read(const std::string &path, const std::string &dataRoot)
{
    return read(path, dataRoot, true);
}

std::vector<ExtensionManifest> discover(const std::vector<std::string> &directories)
{
    std::vector<ExtensionManifest> result;
    std::unordered_set<std::string> seenPaths;
    std::unordered_map<std::string, std::size_t> ids;
    for (const auto &directory : directories) {
        if (directory.empty()) continue;
        std::error_code ec;
        const std::filesystem::path dirFs(directory);
        if (!std::filesystem::is_directory(dirFs, ec) || ec) continue;
        std::vector<std::filesystem::path> entries;
        for (const auto &entry : std::filesystem::directory_iterator(dirFs, ec)) {
            if (ec) break;
            const auto fileName = entry.path().filename().string();
            if (!fileName.ends_with(".extension.json")) continue;
            std::error_code regEc;
            if (!entry.is_regular_file(regEc) || regEc) continue;
            entries.push_back(entry.path());
        }
        std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
            return a.filename().string() < b.filename().string();
        });
        for (const auto &entryPath : entries) {
            std::error_code canonEc;
            const auto canonicalFs = std::filesystem::canonical(entryPath, canonEc);
            const std::string canonical = canonEc ? std::string{} : canonicalFs.string();
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            std::error_code absEc;
            const auto absFs = std::filesystem::absolute(entryPath, absEc);
            const std::string absPathStr = (absEc ? entryPath : absFs).string();
            auto manifest = read(absPathStr, {}, false);
            const auto previous = ids.find(manifest.status.id);
            if (previous != ids.end()) {
                auto &other = result[previous->second];
                other.valid = false;
                other.status.missingRequirements.clear();
                other.status.state = ExtensionStatus::State::Refused;
                other.status.message = other.status.lastError = "Duplicate extension identifier";
                continue;
            }
            ids.emplace(manifest.status.id, result.size());
            result.push_back(std::move(manifest));
        }
    }
    return result;
}
} // namespace ExtensionManifestReader
