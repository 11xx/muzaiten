#include "extensions/ExtensionManifest.h"
#include "runtime/JsonQt.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Utf8.h"

#include <QHash>
#include <QSet>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {
struct CachedFileDigest {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    timespec mtim{};
    timespec ctim{};
    qint64 recordedWallNs = 0;
    QByteArray sha256;
};

qint64 realtimeNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

qint64 timespecToNs(const timespec &ts)
{
    return static_cast<qint64>(ts.tv_sec) * 1000000000LL + static_cast<qint64>(ts.tv_nsec);
}

bool statMatches(const CachedFileDigest &entry, const struct stat &st)
{
    // Guard against coarse filesystem timestamp collisions on rapid in-place writes.
    constexpr qint64 kRacyThresholdNs = 20LL * 1000 * 1000;
    const qint64 latestTouchNs = std::max(timespecToNs(st.st_mtim), timespecToNs(st.st_ctim));
    if (entry.recordedWallNs - latestTouchNs < kRacyThresholdNs) return false;
    return entry.dev == st.st_dev && entry.ino == st.st_ino && entry.size == st.st_size
        && entry.mtim.tv_sec == st.st_mtim.tv_sec && entry.mtim.tv_nsec == st.st_mtim.tv_nsec
        && entry.ctim.tv_sec == st.st_ctim.tv_sec && entry.ctim.tv_nsec == st.st_ctim.tv_nsec;
}

bool isLowerAlnumChar(char16_t u) noexcept
{
    return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
}

bool matchesIdPattern(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64 || !isLowerAlnumChar(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnumChar(u) && u != u'.' && u != u'-') return false;
    }
    return true;
}

bool matchesServicePattern(QStringView s) noexcept
{
    if (s.isEmpty() || !isLowerAlnumChar(s[0].unicode())) return false;
    bool prevSep = false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (u == u'.' || u == u'-') {
            if (prevSep) return false;
            prevSep = true;
        } else if (isLowerAlnumChar(u)) {
            prevSep = false;
        } else {
            return false;
        }
    }
    return !prevSep;
}

bool matchesItemPattern(QStringView s) noexcept
{
    if (s.isEmpty() || !(s[0].unicode() >= u'a' && s[0].unicode() <= u'z')) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnumChar(u) && u != u'-') return false;
    }
    return true;
}

bool cachedFileSha256(const QString &canonicalPath, QByteArray &outDigest, qint64 maxBytes = 256LL << 20)
{
    const QByteArray encoded = canonicalPath.toUtf8();
    struct stat st{};
    if (::stat(encoded.constData(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;

    static std::mutex cacheMutex;
    static QHash<QString, CachedFileDigest> cache;
    static QVector<QString> order;
    {
        std::scoped_lock lock(cacheMutex);
        if (const auto it = cache.constFind(canonicalPath); it != cache.cend() && statMatches(*it, st)) {
            outDigest = it->sha256;
            return true;
        }
    }

    const int fd = ::open(encoded.constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat before{}, after{};
    if (::fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 || before.st_size > maxBytes) {
        ::close(fd);
        return false;
    }
    muzaiten::native::Sha256Hasher hash;
    std::array<char, 65536> buf{};
    qint64 total = 0;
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
    const auto digest = hash.finalizeBytes();
    outDigest = QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
    if (stable) {
        const qint64 nowNs = realtimeNowNs();
        std::scoped_lock lock(cacheMutex);
        if (!cache.contains(canonicalPath)) {
            if (order.size() >= 512) cache.remove(order.takeFirst());
            order.append(canonicalPath);
        }
        cache.insert(canonicalPath, CachedFileDigest{
            after.st_dev, after.st_ino, after.st_size, after.st_mtim, after.st_ctim, nowNs, outDigest
        });
    }
    return true;
}
}

namespace ExtensionManifestReader {
static ExtensionManifest read(const QString &path, bool verifyExecutable)
{
    ExtensionManifest result;
    std::error_code absEc;
    const std::filesystem::path rawFsPath(path.toStdString());
    const std::filesystem::path absFsPath = std::filesystem::absolute(rawFsPath, absEc);
    const std::filesystem::path manifestFsPath = absEc ? rawFsPath : absFsPath.lexically_normal();
    result.path = QString::fromStdString(manifestFsPath.string());
    const QString fileName = QString::fromStdString(manifestFsPath.filename().string());
    result.status.id = fileName.chopped(QStringLiteral(".extension.json").size());
    result.status.name = result.status.id;
    result.status.state = ExtensionStatus::State::Refused;
    auto fail = [&](const QString &message) {
        result.status.message = message;
        result.status.lastError = message;
        return result;
    };
    const auto fileContent = muzaiten::native::readFileText(rawFsPath, 1024 * 1024);
    if (!fileContent)
        return fail(QStringLiteral("Cannot read extension manifest within size limit"));
    if (!muzaiten::native::isValidUtf8(*fileContent)) return fail(QStringLiteral("Invalid extension manifest UTF-8"));
    const QByteArray bytes(fileContent->data(), static_cast<qsizetype>(fileContent->size()));
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    const auto parsedDoc = muzaiten::native::parseJson(*fileContent);
    if (!parsedDoc || !parsedDoc->is_object())
        return fail(QStringLiteral("Invalid extension manifest JSON"));
    const Json &object = *parsedDoc;
    const QString id = jsonqt::qstr(object, "id");
    if (!matchesIdPattern(id)) return fail(QStringLiteral("Invalid extension identifier"));
    result.status.id = id;
    if (const Json *mv = muzaiten::native::findField(object, "manifest_version");
        mv == nullptr || !mv->is_number() || muzaiten::native::getInt(*mv) != 1)
        return fail(QStringLiteral("Unsupported extension manifest version"));
    const Json *versionsPtr = muzaiten::native::getArray(object, "protocol_versions");
    if (versionsPtr == nullptr || versionsPtr->empty() || versionsPtr->size() > 16)
        return fail(QStringLiteral("Invalid extension protocol versions"));
    QStringList protocols;
    QSet<int> seenProtocolVersions;
    for (const Json &value : *versionsPtr) {
        const auto versionOpt = muzaiten::native::getInt(value);
        if (!versionOpt.has_value() || *versionOpt < 1 || *versionOpt > 65535
            || seenProtocolVersions.contains(*versionOpt))
            return fail(QStringLiteral("Invalid or duplicate extension protocol version"));
        seenProtocolVersions.insert(*versionOpt);
        result.protocolVersions.push_back(*versionOpt);
        protocols.append(QStringLiteral("protocol-%1").arg(*versionOpt));
    }

    QSet<QString> declaredFeatures;
    QStringList missing;
    for (const char *key : {"requires_features", "optional_features"}) {
        const Json *field = muzaiten::native::findField(object, key);
        if (field == nullptr) continue;
        if (!field->is_array() || field->size() > 64)
            return fail(QStringLiteral("Invalid extension host feature list"));
        for (const Json &value : *field) {
            const QString name = jsonqt::qstrVal(value);
            if (!matchesIdPattern(name) || declaredFeatures.contains(name))
                return fail(QStringLiteral("Invalid or duplicate extension host feature"));
            declaredFeatures.insert(name);
            if (ExtensionProtocol::features.contains(name))
                result.negotiatedFeatures.append(name);
            else if (std::string_view(key) == "requires_features") {
                const QString diagnostic = ExtensionProtocol::unavailableFeatures.contains(name)
                    ? name : QStringLiteral("unknown-feature");
                if (!missing.contains(diagnostic)) missing.append(diagnostic);
            }
        }
    }
    const bool commonProtocol = std::ranges::any_of(ExtensionProtocol::versions,
        [&](const Json &version) {
            const auto v = muzaiten::native::getInt(version);
            return v.has_value() && seenProtocolVersions.contains(*v);
        });
    if (!commonProtocol || !missing.isEmpty()) {
        auto &status = result.status;
        status.name = id;
        status.state = ExtensionStatus::State::NeedsUpdate;
        status.lastError = commonProtocol ? QStringLiteral("missing_host_feature") : QStringLiteral("unsupported_protocol");
        status.missingRequirements = commonProtocol ? missing : protocols + missing;
        return result;
    }
    for (const char *key : {"args", "capabilities", "optional_capabilities", "actions"}) {
        if (const Json *v = muzaiten::native::findField(object, key); v != nullptr && !v->is_array())
            return fail(QStringLiteral("Extension manifest lists must be arrays"));
    }
    result.status.name = jsonqt::qstr(object, "name");
    result.status.version = jsonqt::qstr(object, "version");
    result.status.publisher = jsonqt::qstr(object, "publisher");
    if (result.status.name.isEmpty() || result.status.name.size() > 80
        || result.status.version.isEmpty() || result.status.version.size() > 80
        || result.status.publisher.size() > 256)
        return fail(QStringLiteral("Invalid extension name, version or publisher"));
    if (const Json *recLabelVal = muzaiten::native::findField(object, "recommendation_label"); recLabelVal != nullptr) {
        if (!recLabelVal->is_string())
            return fail(QStringLiteral("Extension recommendation_label must be a string"));
        const QString rawLabel = jsonqt::qstrVal(*recLabelVal);
        const QString trimmedLabel = rawLabel.trimmed();
        const auto hasForbiddenChar = [](const QString &text) {
            return std::ranges::any_of(text, [](QChar ch) {
                const char16_t u = ch.unicode();
                return ch == QChar::Null || ch == QLatin1Char('\t') || ch == QLatin1Char('\r')
                    || ch == QLatin1Char('\n') || ch.category() == QChar::Other_Control
                    || ch.category() == QChar::Separator_Line || ch.category() == QChar::Separator_Paragraph
                    || u == 0x061C || u == 0x200E || u == 0x200F
                    || (u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069);
            });
        };
        if (trimmedLabel.isEmpty() || trimmedLabel.size() > 48 || trimmedLabel.toUtf8().size() > 80
            || !trimmedLabel.isValidUtf16() || hasForbiddenChar(rawLabel))
            return fail(QStringLiteral("Invalid extension recommendation_label"));
        result.status.recommendationLabel = trimmedLabel;
    }
    const QString executable = jsonqt::qstr(object, "executable");
    const std::filesystem::path manifestParentDir = manifestFsPath.parent_path();
    const std::filesystem::path execCandidate = executable.isEmpty()
        ? std::filesystem::path{}
        : (std::filesystem::path(executable.toStdString()).is_absolute()
               ? std::filesystem::path(executable.toStdString())
               : (manifestParentDir / executable.toStdString()));
    struct stat execStat{};
    std::error_code execCanonEc;
    const auto canonicalExec = execCandidate.empty()
        ? std::filesystem::path{}
        : std::filesystem::canonical(execCandidate, execCanonEc);
    if (executable.isEmpty() || execCanonEc
        || ::stat(canonicalExec.c_str(), &execStat) != 0
        || !S_ISREG(execStat.st_mode)
        || ::access(canonicalExec.c_str(), X_OK) != 0
        || (execStat.st_mode & S_IWOTH) != 0)
        return fail(QStringLiteral("Extension executable must be a non-world-writable executable file"));
    result.status.executable = QString::fromStdString(canonicalExec.string());
    const Json args = jsonqt::fieldArray(object, "args");
    if (args.size() > 64) return fail(QStringLiteral("Too many extension arguments"));
    for (const Json &arg : args) {
        const QString s = jsonqt::qstrVal(arg);
        if (!arg.is_string() || s.size() > 4096 || s.contains(QChar::Null))
            return fail(QStringLiteral("Invalid extension argument"));
        result.arguments.append(s);
    }
    const QStringList supported{QStringLiteral("actions"), QStringLiteral("media.resolve"),
        QStringLiteral("playback.report"), QStringLiteral("connections"), QStringLiteral("work.status"),
        QStringLiteral("auth.interaction"), ExtensionCatalogue::capability, ExtensionArtwork::capability,
        QStringLiteral("lease"), QStringLiteral("library.read"), QStringLiteral("library.command"),
        QStringLiteral("playlists.write"), QStringLiteral("radio")};
    const QStringList optionalOnly{QString::fromStdString(ExtensionSecrets::capability), QStringLiteral("library.files")};
    QSet<QString> declared;
    for (const char *key : {"capabilities", "optional_capabilities"}) {
        const bool required = std::string_view(key) == "capabilities";
        const Json list = jsonqt::fieldArray(object, key);
        if (list.size() > 64) return fail(QStringLiteral("Too many extension capabilities"));
        for (const Json &capability : list) {
            const QString token = jsonqt::qstrVal(capability);
            if (!matchesIdPattern(token) || declared.contains(token))
                return fail(QStringLiteral("Invalid or duplicate extension capability"));
            declared.insert(token);
            if (required) {
                result.status.capabilities.append(token);
                if (!supported.contains(token)) return fail(QStringLiteral("Unsupported required extension capability"));
            } else {
                result.status.optionalCapabilities.append(token);
                if (supported.contains(token) || optionalOnly.contains(token))
                    result.status.availableOptional.append(token);
            }
        }
    }
    const Json *slotsValue = muzaiten::native::findField(object, "secret_slots");
    if (result.status.optionalCapabilities.contains(ExtensionSecrets::capability)) {
        const Json registered = (slotsValue != nullptr && slotsValue->is_array()) ? *slotsValue : Json::array();
        if (!declared.contains(QStringLiteral("connections")) || registered.empty() || registered.size() > 16)
            return fail(QStringLiteral("Extension secrets require connections and one to sixteen registered slots"));
        for (const Json &value : registered) {
            const QString slot = jsonqt::qstrVal(value);
            if (!matchesIdPattern(slot) || result.secretSlots.contains(slot))
                return fail(QStringLiteral("Invalid or duplicate secret slot"));
            result.secretSlots.append(slot);
        }
    } else if (slotsValue != nullptr) {
        return fail(QStringLiteral("Secret slots require the optional secrets capability"));
    }
    QSet<QString> actionIds;
    const Json actions = jsonqt::fieldArray(object, "actions");
    if (actions.size() > 100) return fail(QStringLiteral("Too many extension actions"));
    for (const Json &action : actions) {
        ExtensionAction a{jsonqt::qstr(action, "id"),
                          jsonqt::qstr(action, "label"),
                          jsonqt::qstr(action, "placement"),
                          jsonqt::qstr(action, "input")};
        if (!declared.contains(QStringLiteral("actions"))
            || !matchesIdPattern(a.id) || actionIds.contains(a.id)
            || a.label.isEmpty() || a.label.size() > 80 || a.label.contains(QLatin1Char('\n'))
            || (a.placement != QStringLiteral("extensions-menu") && a.placement != QStringLiteral("catalogue"))
            || (a.input != QStringLiteral("none") && a.input != QStringLiteral("text")))
            return fail(QStringLiteral("Invalid extension action"));
        if (const Json *catalogue = muzaiten::native::findField(action, "catalogue"); catalogue != nullptr) {
            a.catalogue = ExtensionCatalogue::Wire::invocation(*catalogue);
            if (!declared.contains(ExtensionCatalogue::capability) || !a.catalogue)
                return fail(QStringLiteral("Invalid native catalogue action declaration"));
        }
        actionIds.insert(a.id);
        result.status.actions.append(a);
    }
    const Json *destinations = muzaiten::native::findField(object, "destinations");
    if (declared.contains(ExtensionCatalogue::capability)) {
        const Json rows = (destinations != nullptr && destinations->is_array()) ? *destinations : Json::array();
        if (destinations == nullptr)
            result.status.destinations.append({QStringLiteral("library"), QStringLiteral("Catalogue")});
        else if (!destinations->is_array() || rows.empty() || rows.size() > 16)
            return fail(QStringLiteral("Catalogue requires one to sixteen destinations"));
        QSet<QString> ids;
        for (const Json &entry : rows) {
            const auto destinationId = jsonqt::qstr(entry, "id");
            const auto label = jsonqt::qstr(entry, "label");
            if (!entry.is_object() || entry.size() != 2 || !matchesIdPattern(destinationId) || ids.contains(destinationId)
                || label.trimmed().isEmpty() || label.size() > 80 || !label.isValidUtf16()
                || std::ranges::any_of(label, [](QChar character) {
                    return character.category() == QChar::Other_Control
                        || character.category() == QChar::Separator_Line
                        || character.category() == QChar::Separator_Paragraph;
                }))
                return fail(QStringLiteral("Invalid or duplicate catalogue destination"));
            ids.insert(destinationId);
            result.status.destinations.append({destinationId, label});
        }
    } else if (destinations != nullptr) {
        return fail(QStringLiteral("Catalogue destinations require the catalogue capability"));
    }
    const Json *servicesValue = muzaiten::native::findField(object, "services");
    if (servicesValue != nullptr) {
        if (!servicesValue->is_array() || servicesValue->empty() || servicesValue->size() > 16)
            return fail(QStringLiteral("Extension manifest services must contain one to sixteen service tokens"));
        QSet<QString> seenServices;
        for (const Json &row : *servicesValue) {
            if (!row.is_string())
                return fail(QStringLiteral("Invalid or duplicate extension service token"));
            const QString token = jsonqt::qstrVal(row);
            if (token.toUtf8().size() > 64 || token.contains(QChar::Null)
                || !matchesServicePattern(token) || seenServices.contains(token))
                return fail(QStringLiteral("Invalid or duplicate extension service token"));
            seenServices.insert(token);
            result.status.services.append(token);
        }
    }
    const Json *capacityValue = muzaiten::native::findField(object, "streaming_capacity");
    if (capacityValue != nullptr) {
        if (!declared.contains(QStringLiteral("media.resolve")) || !capacityValue->is_object())
            return fail(QStringLiteral("Streaming capacity requires media.resolve and an object"));
        const Json &capacity = *capacityValue;
        if (capacity.size() < 3 || capacity.size() > 4)
            return fail(QStringLiteral("Invalid streaming capacity fields"));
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
            return fail(QStringLiteral("Invalid streaming capacity limit"));
        if (capacity.contains("max_prefetch_depth")
            && !readInteger("max_prefetch_depth", 1, 3, caps.maxPrefetchDepth))
            return fail(QStringLiteral("Invalid maximum prefetch depth"));
        for (auto it = capacity.begin(); it != capacity.end(); ++it) {
            if (it.key() != "peak_live_leases"
                && it.key() != "concurrent_reads"
                && it.key() != "min_speculative_resolve_interval_ms"
                && it.key() != "max_prefetch_depth")
                return fail(QStringLiteral("Unknown streaming capacity field"));
        }
        caps.declared = true;
        if (!object.contains("requires_features") && !object.contains("optional_features")
            && capacity.contains("max_prefetch_depth"))
            result.negotiatedFeatures.append(ExtensionProtocol::prefetch);
    }
    const Json *serviceItemsValue = muzaiten::native::findField(object, "service_items");
    if (serviceItemsValue != nullptr) {
        if (result.status.services.isEmpty())
            return fail(QStringLiteral("Extension service_items require declared services"));
        if (!serviceItemsValue->is_object())
            return fail(QStringLiteral("Extension manifest service_items must be an object"));
        const QStringList validSubjectKinds{
            QStringLiteral("track"), QStringLiteral("recording"), QStringLiteral("release"),
            QStringLiteral("release_group"), QStringLiteral("artist"), QStringLiteral("work"),
            QStringLiteral("playlist"), QStringLiteral("genre"), QStringLiteral("link")
        };
        const auto wellKnownSubjectForItem = [](const QString &item) -> QString {
            if (item == QLatin1String("track")) return QStringLiteral("track");
            if (item == QLatin1String("recording")) return QStringLiteral("recording");
            if (item == QLatin1String("album") || item == QLatin1String("release")) return QStringLiteral("release");
            if (item == QLatin1String("release-group")) return QStringLiteral("release_group");
            if (item == QLatin1String("artist")) return QStringLiteral("artist");
            if (item == QLatin1String("work")) return QStringLiteral("work");
            if (item == QLatin1String("playlist")) return QStringLiteral("playlist");
            if (item == QLatin1String("genre")) return QStringLiteral("genre");
            if (item == QLatin1String("link")) return QStringLiteral("link");
            return {};
        };
        const Json &itemsObj = *serviceItemsValue;
        QStringList subjectKeys = jsonqt::objectKeys(itemsObj);
        subjectKeys.sort();
        bool hasRecording = false;
        bool hasTrack = false;
        int explicitPlayableCount = 0;
        for (const QString &subjectKey : subjectKeys) {
            if (!validSubjectKinds.contains(subjectKey))
                return fail(QStringLiteral("Invalid subject kind in extension service_items"));
            const Json *entryValue = muzaiten::native::findField(itemsObj, jsonqt::jstr(subjectKey));
            if (entryValue == nullptr || !entryValue->is_object())
                return fail(QStringLiteral("Invalid extension service_items entry"));
            const Json &entryObj = *entryValue;
            for (auto it = entryObj.begin(); it != entryObj.end(); ++it) {
                if (it.key() != "item" && it.key() != "service" && it.key() != "playable")
                    return fail(QStringLiteral("Unknown field in extension service_items entry"));
            }
            const Json *itemValue = muzaiten::native::findField(entryObj, "item");
            if (itemValue == nullptr || !itemValue->is_string())
                return fail(QStringLiteral("Invalid item token in extension service_items"));
            const QString itemToken = jsonqt::qstrVal(*itemValue);
            if (itemToken.toUtf8().size() > 64 || itemToken.contains(QChar::Null)
                || !matchesItemPattern(itemToken))
                return fail(QStringLiteral("Invalid item token in extension service_items"));
            const QString wellKnown = wellKnownSubjectForItem(itemToken);
            if (!wellKnown.isEmpty() && wellKnown != subjectKey)
                return fail(QStringLiteral("Incompatible item token for subject kind in extension service_items"));
            QString serviceToken = result.status.services.first();
            if (const Json *serviceVal = muzaiten::native::findField(entryObj, "service"); serviceVal != nullptr) {
                const QString svc = jsonqt::qstrVal(*serviceVal);
                if (!serviceVal->is_string() || !result.status.services.contains(svc))
                    return fail(QStringLiteral("Extension service_items entry references an undeclared service"));
                serviceToken = svc;
            }
            std::optional<bool> playable;
            if (const Json *playableVal = muzaiten::native::findField(entryObj, "playable"); playableVal != nullptr) {
                if (!playableVal->is_boolean())
                    return fail(QStringLiteral("Extension service_items playable flag must be a boolean"));
                if (subjectKey != QLatin1String("recording") && subjectKey != QLatin1String("track"))
                    return fail(QStringLiteral("Only recording and track service_items may set playable"));
                playable = playableVal->get<bool>();
            }
            if (subjectKey == QLatin1String("recording")) {
                hasRecording = true;
                if (playable.value_or(false)) ++explicitPlayableCount;
            } else if (subjectKey == QLatin1String("track")) {
                hasTrack = true;
                if (playable.value_or(false)) ++explicitPlayableCount;
            }
            result.status.serviceItems.append(ExtensionServiceItem{
                subjectKey.toStdString(), serviceToken.toStdString(), itemToken.toStdString(), playable});
        }
        if (hasRecording && hasTrack && explicitPlayableCount != 1)
            return fail(QStringLiteral("Extension service_items declaring both recording and track must mark exactly one as playable"));
    }
    const Json *activationCheckValue = muzaiten::native::findField(object, "activation_check");
    if (activationCheckValue != nullptr) {
        if (!activationCheckValue->is_object())
            return fail(QStringLiteral("Extension manifest activation_check must be an object"));
        const Json &checkObj = *activationCheckValue;
        for (auto it = checkObj.begin(); it != checkObj.end(); ++it) {
            if (it.key() != "mode" && it.key() != "args"
                && it.key() != "timeout_ms" && it.key() != "requires_network")
                return fail(QStringLiteral("Unknown field in extension activation_check"));
        }
        const Json *modeVal = muzaiten::native::findField(checkObj, "mode");
        if (modeVal == nullptr || !modeVal->is_string() || modeVal->get_ref<const std::string &>() != "command")
            return fail(QStringLiteral("Unsupported extension activation_check mode"));
        const Json *argsVal = muzaiten::native::findField(checkObj, "args");
        if (argsVal == nullptr || !argsVal->is_array() || argsVal->empty() || argsVal->size() > 16)
            return fail(QStringLiteral("Extension activation_check args must contain one to sixteen arguments"));
        ExtensionActivationCheck check;
        for (const Json &argVal : *argsVal) {
            if (!argVal.is_string())
                return fail(QStringLiteral("Invalid extension activation_check argument"));
            const QString text = jsonqt::qstrVal(argVal);
            const qsizetype utf8Size = text.toUtf8().size();
            if (utf8Size < 1 || utf8Size > 256 || text.contains(QChar::Null)
                || text.contains(QLatin1Char('\r')) || text.contains(QLatin1Char('\n')))
                return fail(QStringLiteral("Invalid extension activation_check argument"));
            check.arguments.append(text);
        }
        if (const Json *timeoutVal = muzaiten::native::findField(checkObj, "timeout_ms"); timeoutVal != nullptr) {
            const auto ms = timeoutVal->is_number() ? muzaiten::native::getInt64(*timeoutVal) : std::nullopt;
            if (!ms.has_value() || *ms < 1000 || *ms > 20000)
                return fail(QStringLiteral("Extension activation_check timeout_ms must be an integer between 1000 and 20000"));
            check.timeoutMs = static_cast<int>(*ms);
        }
        if (const Json *networkVal = muzaiten::native::findField(checkObj, "requires_network"); networkVal != nullptr) {
            if (!networkVal->is_boolean())
                return fail(QStringLiteral("Extension activation_check requires_network must be a boolean"));
            check.requiresNetwork = networkVal->get<bool>();
        }
        check.declared = true;
        result.activationCheck = std::move(check);
    }
    if (const Json *settingsValue = muzaiten::native::findField(object, "settings"); settingsValue != nullptr) {
        if (settingsValue->is_null())
            return fail(QStringLiteral("Extension manifest settings must be an array"));
        auto parsedSettings = ExtensionSettings::parseManifestSettings(*settingsValue);
        if (!parsedSettings) return fail(parsedSettings.error());
        result.status.settings = std::move(*parsedSettings);
    }
    if (verifyExecutable) {
        QByteArray binaryHash;
        if (!cachedFileSha256(result.status.executable, binaryHash))
            return fail(QStringLiteral("Cannot fingerprint extension executable"));
        muzaiten::native::Sha256Hasher hash;
        hash.update(std::string_view(bytes.constData(), static_cast<size_t>(bytes.size())));
        hash.update(std::string_view("\0", 1));
        const QByteArray execUtf8 = result.status.executable.toUtf8();
        hash.update(std::string_view(execUtf8.constData(), static_cast<size_t>(execUtf8.size())));
        hash.update(std::string_view("\0", 1));
        hash.update(std::string_view(binaryHash.constData(), static_cast<size_t>(binaryHash.size())));
        const auto isScriptOrCodeArg = [](const std::filesystem::path &canonicalPath) {
            if (::access(canonicalPath.c_str(), X_OK) == 0) return true;
            std::string ext = canonicalPath.extension().string();
            if (!ext.empty() && ext.front() == '.') ext.erase(ext.begin());
            const QString suffix = QString::fromStdString(ext).toLower();
            static const QSet<QString> codeSuffixes{
                QStringLiteral("py"), QStringLiteral("pyw"), QStringLiteral("js"), QStringLiteral("mjs"),
                QStringLiteral("cjs"), QStringLiteral("ts"), QStringLiteral("mts"), QStringLiteral("cts"),
                QStringLiteral("sh"), QStringLiteral("bash"), QStringLiteral("zsh"), QStringLiteral("rb"),
                QStringLiteral("pl"), QStringLiteral("lua"), QStringLiteral("php"), QStringLiteral("jar"),
                QStringLiteral("wasm"),
            };
            if (codeSuffixes.contains(suffix)) return true;
            const int fd = ::open(canonicalPath.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) return false;
            char hdr[2]{};
            const ssize_t n = ::read(fd, hdr, 2);
            ::close(fd);
            return n == 2 && hdr[0] == '#' && hdr[1] == '!';
        };
        for (qsizetype i = 0; i < result.arguments.size(); ++i) {
            const QString &arg = result.arguments.at(i);
            if (arg.isEmpty() || arg.startsWith(QLatin1Char('-'))) continue;
            if (i > 0 && result.arguments.at(i - 1).startsWith(QStringLiteral("--"))
                && !result.arguments.at(i - 1).contains(QLatin1Char('='))) {
                continue;
            }
            const std::filesystem::path argRaw(arg.toStdString());
            const std::filesystem::path argFull = argRaw.is_absolute() ? argRaw : (manifestParentDir / argRaw);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(argFull, ec) || ec) continue;
            const auto canonicalArgFs = std::filesystem::canonical(argFull, ec);
            if (ec || canonicalArgFs.empty() || !isScriptOrCodeArg(canonicalArgFs)) continue;
            const QString canonicalArg = QString::fromStdString(canonicalArgFs.string());
            QByteArray argHash;
            if (!cachedFileSha256(canonicalArg, argHash))
                return fail(QStringLiteral("Cannot fingerprint extension script argument"));
            hash.update(std::string_view("\0arg\0", 5));
            const std::string idxStr = std::to_string(i);
            hash.update(idxStr);
            hash.update(std::string_view("\0", 1));
            const QByteArray canonicalArgUtf8 = canonicalArg.toUtf8();
            hash.update(std::string_view(canonicalArgUtf8.constData(), static_cast<size_t>(canonicalArgUtf8.size())));
            hash.update(std::string_view("\0", 1));
            hash.update(std::string_view(argHash.constData(), static_cast<size_t>(argHash.size())));
        }
        const std::string hex = hash.finalizeHex();
        result.fingerprint = QByteArray(hex.data(), static_cast<qsizetype>(hex.size()));
    }
    result.valid = true;
    result.status.state = ExtensionStatus::State::Disabled;
    return result;
}

ExtensionManifest read(const QString &path)
{
    return read(path, true);
}

QVector<ExtensionManifest> discover(const QStringList &directories)
{
    QVector<ExtensionManifest> result;
    QSet<QString> seenPaths;
    QHash<QString, qsizetype> ids;
    for (const auto &directory : directories) {
        if (directory.isEmpty()) continue;
        std::error_code ec;
        const std::filesystem::path dirFs(directory.toStdString());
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
            const QString canonical = canonEc ? QString{} : QString::fromStdString(canonicalFs.string());
            if (seenPaths.contains(canonical)) continue;
            seenPaths.insert(canonical);
            std::error_code absEc;
            const auto absFs = std::filesystem::absolute(entryPath, absEc);
            const QString absPathStr = QString::fromStdString((absEc ? entryPath : absFs).string());
            auto manifest = read(absPathStr, false);
            const auto previous = ids.constFind(manifest.status.id);
            if (previous != ids.cend()) {
                auto &other = result[*previous];
                other.valid = false;
                other.status.missingRequirements.clear();
                other.status.state = ExtensionStatus::State::Refused;
                other.status.message = other.status.lastError = QStringLiteral("Duplicate extension identifier");
                continue;
            }
            ids.insert(manifest.status.id, result.size());
            result.append(std::move(manifest));
        }
    }
    return result;
}
}
