#include "extensions/ExtensionHostInternal.h"

#include <cstdlib>

namespace muzaiten::extension_host_detail {
using muzaiten::native::Json;

namespace {
std::string truncateCodePoints(std::string_view text, std::size_t maxCodePoints)
{
    std::size_t offset = 0;
    std::size_t count = 0;
    char32_t cp = 0;
    while (offset < text.size() && count < maxCodePoints) {
        const std::size_t consumed = muzaiten::native::decodeUtf8(text, offset, cp);
        if (consumed == 0) break;
        offset += consumed;
        ++count;
    }
    return std::string(text.substr(0, offset));
}

bool isSpaceAt(std::string_view text, std::size_t offset, std::size_t &consumedOut) noexcept
{
    char32_t cp = 0;
    consumedOut = muzaiten::native::decodeUtf8(text, offset, cp);
    return consumedOut > 0 && muzaiten::native::isUnicodeSpace(cp);
}
} // namespace

ExtensionSecretBackend readSecretBackend(SettingsStore &settings)
{
    const auto saved = settings.setting(secretBackendSetting);
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::SessionMemory))
        return ExtensionSecretBackend::SessionMemory;
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::Passphrase))
        return ExtensionSecretBackend::Passphrase;
    return ExtensionSecretBackend::Keyring;
}

std::int64_t now()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::string approvalKey(const std::string &id) { return std::string("extensions/approval/") + id; }

Approval readApproval(const std::string &setting)
{
    if (setting.empty()) return {};
    const auto parsed = muzaiten::native::parseJsonObject(setting);
    if (!parsed || parsed->empty()) return {setting, {}, true, true, {}};
    const Json &object = *parsed;
    Approval approval{muzaiten::native::getString(object, "fingerprint"), {},
                      muzaiten::native::getBool(object, "enabled", false), false,
                      muzaiten::native::getString(object, "version")};
    approval.capabilities = muzaiten::native::getStringList(object, "approved");
    approval.requested = muzaiten::native::getObjectOrEmpty(object, "requested");
    return approval;
}

std::vector<std::string> grantFor(const ExtensionManifest &manifest, const Approval &approval)
{
    if (!manifest.valid || !approval.enabled || manifest.fingerprint.empty()
        || manifest.fingerprint != approval.fingerprint) return {};
    std::vector<std::string> grant = manifest.status.capabilities;
    for (const auto &capability : manifest.status.availableOptional)
        if (!approval.legacy && containsStr(approval.capabilities, capability)) grant.push_back(capability);
    return grant;
}

std::vector<std::string> unreviewedCapabilities(const ExtensionStatus &status, const Approval &approval)
{
    std::vector<std::string> added;
    const auto declined = muzaiten::native::getStringList(approval.requested, "optional");
    for (const auto &capability : status.capabilities)
        if (approval.legacy || !containsStr(approval.capabilities, capability)) added.push_back(capability);
    for (const auto &capability : status.optionalCapabilities)
        if ((approval.legacy || !containsStr(approval.capabilities, capability)) && !containsStr(declined, capability))
            added.push_back(capability);
    return added;
}

Json failure(const std::string &error) { return Json{{"ok", false}, {"error", error}}; }

std::string plainText(const std::string &text)
{
    const std::string safe = truncateCodePoints(text, 4096);
    std::string out;
    std::size_t pos = 0;
    const std::size_t len = safe.size();
    const std::string_view sv(safe);
    while (pos < len) {
        const std::size_t sep = safe.find("://", pos);
        if (sep == std::string::npos) {
            if (!out.empty()) out.append(sv.substr(pos));
            break;
        }
        std::size_t start = std::string::npos;
        if (sep >= 5 && muzaiten::native::equalsIgnoreCaseAscii(sv.substr(sep - 5, 5), "https")) {
            start = sep - 5;
        } else if (sep >= 4 && (muzaiten::native::equalsIgnoreCaseAscii(sv.substr(sep - 4, 4), "http")
                                || muzaiten::native::equalsIgnoreCaseAscii(sv.substr(sep - 4, 4), "file"))) {
            start = sep - 4;
        }
        const std::size_t afterSep = sep + 3;
        std::size_t step = 0;
        if (start != std::string::npos && start >= pos && afterSep < len && !isSpaceAt(sv, afterSep, step)) {
            std::size_t end = afterSep;
            while (end < len) {
                std::size_t charLen = 0;
                if (isSpaceAt(sv, end, charLen) || charLen == 0) break;
                end += charLen;
            }
            if (out.empty()) out.reserve(len);
            out.append(sv.substr(pos, start - pos));
            out.append("[redacted URL]");
            pos = end;
        } else {
            if (!out.empty()) out.append(sv.substr(pos, afterSep - pos));
            pos = afterSep;
        }
    }
    return muzaiten::SecretRedactor::global().redactString(out.empty() ? safe : out);
}

} // namespace muzaiten::extension_host_detail

namespace {
using muzaiten::extension_host_detail::Approval;
using muzaiten::extension_host_detail::approvalKey;
using muzaiten::extension_host_detail::containsStr;
using muzaiten::extension_host_detail::failure;
using muzaiten::extension_host_detail::grantFor;
using muzaiten::extension_host_detail::maxConcurrentSignIns;
using muzaiten::extension_host_detail::now;
using muzaiten::extension_host_detail::plainText;
using muzaiten::extension_host_detail::readApproval;
using muzaiten::extension_host_detail::readSecretBackend;
using muzaiten::extension_host_detail::secretBackendSetting;

template <typename Map, typename Key>
auto mapValue(const Map &map, const Key &key) -> typename Map::mapped_type
{
    if (const auto it = map.find(key); it != map.end()) return it->second;
    return {};
}

template <typename Map, typename Key>
auto mapTake(Map &map, const Key &key) -> typename Map::mapped_type
{
    if (const auto it = map.find(key); it != map.end()) {
        auto val = std::move(it->second);
        map.erase(it);
        return val;
    }
    return {};
}

template <typename Map>
auto mapKeys(const Map &map) -> std::vector<typename Map::key_type>
{
    std::vector<typename Map::key_type> out;
    out.reserve(map.size());
    for (const auto &[k, _] : map) out.push_back(k);
    return out;
}

template <typename Map>
auto mapValues(const Map &map) -> std::vector<typename Map::mapped_type>
{
    std::vector<typename Map::mapped_type> out;
    out.reserve(map.size());
    for (const auto &[_, v] : map) out.push_back(v);
    return out;
}

std::string truncateCodePoints(std::string_view text, std::size_t maxCodePoints)
{
    std::size_t offset = 0;
    std::size_t count = 0;
    char32_t cp = 0;
    while (offset < text.size() && count < maxCodePoints) {
        const std::size_t consumed = muzaiten::native::decodeUtf8(text, offset, cp);
        if (consumed == 0) break;
        offset += consumed;
        ++count;
    }
    return std::string(text.substr(0, offset));
}

std::string joinStrings(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(items[i]);
    }
    return out;
}

std::optional<ExtensionSecrets::Operation> secretMethod(const std::string &method)
{
    using Operation = ExtensionSecrets::Operation;
    if (method == std::string("secrets.get")) return Operation::Get;
    if (method == std::string("secrets.put")) return Operation::Put;
    if (method == std::string("secrets.delete")) return Operation::Delete;
    return {};
}
std::optional<std::string> secretText(std::string_view sv)
{
    // Strict UTF-8 check preserves leading U+FEFF BOM and embedded NUL bytes natively.
    if (!muzaiten::native::isValidUtf8(sv)) return {};
    return std::string(sv);
}

using muzaiten::native::Json;

void copyField(Json &dst, std::string_view dstKey, const Json &src, std::string_view srcKey)
{
    if (const Json *val = muzaiten::native::findField(src, srcKey)) {
        dst[std::string(dstKey)] = *val;
    } else {
        dst.erase(std::string(dstKey));
    }
}

Json releaseRecordFor(const ExtensionReleaseStore &store, const std::string &id)
{
    return muzaiten::native::getObjectOrEmpty(store.records(), id);
}

Json requestedCapabilities(const ExtensionStatus &status)
{
    auto required = status.capabilities;
    auto optional = status.optionalCapabilities;
    std::ranges::sort(required);
    std::ranges::sort(optional);
    return Json{{"required", muzaiten::native::toJsonStringArray(required)},
                {"optional", muzaiten::native::toJsonStringArray(optional)}};
}
bool saveApproval(SettingsStore &settings, const std::string &id, const Approval &approval)
{
    Json value = {{"fingerprint", approval.fingerprint},
                  {"approved", muzaiten::native::toJsonStringArray(approval.capabilities)},
                  {"enabled", approval.enabled}};
    if (!approval.requested.empty()) value["requested"] = approval.requested;
    if (!approval.version.empty()) value["version"] = approval.version;
    return settings.setSetting(approvalKey(id), muzaiten::native::dumpJson(value));
}
bool workCount(const Json *value, int &count)
{
    if (!value) return false;
    const auto number = muzaiten::native::getInt64(*value);
    if (!number || *number < 0 || *number > std::numeric_limits<int>::max()) return false;
    count = static_cast<int>(*number);
    return true;
}
bool validReportContextValue(const Json &value, int depth = 0)
{
    if (depth > 8) return false;
    if (value.is_string()) return value.get_ref<const std::string &>().find("://") == std::string::npos;
    if (value.is_array()) {
        for (const auto &item : value) if (!validReportContextValue(item, depth + 1)) return false;
        return true;
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            const auto lower = muzaiten::native::toLowerAscii(it.key());
            if (lower == std::string("url") || lower == std::string("uri")
                || lower == std::string("token") || lower == std::string("access_token")
                || lower == std::string("refresh_token") || lower == std::string("authorization")
                || lower == std::string("credentials") || lower == std::string("password")
                || lower == std::string("secret"))
                return false;
            if (!validReportContextValue(it.value(), depth + 1)) return false;
        }
        return true;
    }
    return true;
}
std::string sanitizeReportErrorCode(const std::string &raw)
{
    static const std::unordered_set<std::string> allowed{
        std::string("playback_failed"), std::string("resolve_failed"),
        std::string("stream_stalled"), std::string("stream_start_timeout"),
        std::string("rendition_unavailable"), std::string("lease_unavailable"),
        std::string("source_unavailable"), std::string("storage_unavailable"),
        std::string("extension_disabled"), std::string("extension_unavailable"),
        std::string("stale_connection"),
    };
    return allowed.contains(raw) ? raw : std::string("playback_failed");
}
std::string normalizeLeaseInvalidationReason(const std::string &raw)
{
    static const std::unordered_set<std::string> allowed{
        std::string("signed_out"), std::string("connection_removed"),
        std::string("connection_replaced"), std::string("quality_changed"),
        std::string("extension_disabled"), std::string("revoked"),
        std::string("expired"), std::string("lease_invalidated"),
    };
    return allowed.contains(raw) ? raw : std::string("lease_invalidated");
}
std::string deferredSelfCheckReasonText(const std::string &reason)
{
    if (reason == std::string("http_timeout"))
        return std::string("Deferred: network timeout during activation self-check");
    if (reason == std::string("upstream_unavailable") || reason == std::string("player_js_missing"))
        return std::string("Deferred: upstream unavailable during activation self-check");
    return std::string("Deferred: offline during activation self-check");
}
std::string joinFsPath(const std::string &base, const std::string &leaf)
{
    return (std::filesystem::path(base) / leaf).string();
}

std::string absoluteParentDir(const std::string &path)
{
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(path), ec);
    const auto parent = (ec ? std::filesystem::path(path) : abs).parent_path();
    return parent.string();
}

bool fsPathExists(const std::string &path)
{
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(path), ec) && !ec;
}

bool isValidServiceToken(std::string_view s) noexcept
{
    const auto isLowerAlnum = [](unsigned char u) noexcept {
        return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9');
    };
    if (s.empty() || !isLowerAlnum(static_cast<unsigned char>(s[0]))) return false;
    bool prevSep = false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const auto u = static_cast<unsigned char>(s[i]);
        if (u == '.' || u == '-') {
            if (prevSep) return false;
            prevSep = true;
        } else if (isLowerAlnum(u)) {
            prevSep = false;
        } else {
            return false;
        }
    }
    return !prevSep;
}

bool isValidExtensionIdToken(std::string_view s) noexcept
{
    const auto isLowerAlnum = [](unsigned char u) noexcept {
        return (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9');
    };
    if (s.empty() || s.size() > 64 || !isLowerAlnum(static_cast<unsigned char>(s[0]))) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const auto u = static_cast<unsigned char>(s[i]);
        if (!isLowerAlnum(u) && u != '.' && u != '-') return false;
    }
    return true;
}

int randomBoundedInt(int upperExclusive)
{
    if (upperExclusive <= 1) return 0;
    const auto bytes = muzaiten::native::randomBytes(4);
    uint32_t value = 0;
    for (uint8_t b : bytes) value = (value << 8u) | b;
    return static_cast<int>(value % static_cast<uint32_t>(upperExclusive));
}
} // namespace

ExtensionHost::Impl::Impl(ExtensionHost *owner, Paths p, SettingsStore &store, Timing limits,
                          muzaiten::native::EventLoop *eventLoop)
    : q(owner), loop(eventLoop != nullptr ? eventLoop : &muzaiten::native::EventLoop::requireCurrent()),
      ownerThread(std::this_thread::get_id()),
      paths(std::move(p)), releases(paths.managedRoot), releaseTimer(*loop), autoDispatch(*loop),
      timing(limits), settings(store), outbox(paths.outboxPath, loop),
      secrets({paths.profileRoot, paths.configRoot,
               absoluteParentDir(paths.outboxPath), paths.dataRoot},
              absoluteParentDir(paths.outboxPath), readSecretBackend(settings)),
      mediaResolver(ExtensionMediaHooks{
          .request = [this](std::string id, std::string method, Json params, auto done, std::uint64_t attempt) {
              return request(id, method, params, std::move(done), attempt);
          },
          .serviceRouting = [this]() {
              return q->serviceRouting();
          },
          .routeTrack = [this](const Track &track, ServiceRoutingTable::TrackUse use) {
              return q->serviceRouting()->routeTrack(track, use);
          },
          .playbackWaitReason = [this](const Track &track, const ServiceRouteResult &route) {
              return q->serviceRouting()->playbackWaitReason(track, route);
          },
          .routedConnection = [this](const ServiceRouteResult &route) {
              return q->serviceRouting()->artworkConnection(route);
          },
          .sharedExtensionDisplay = [this](const Track &track) {
              return q->sharedExtensionDisplay(track);
          },
          .cancel = [this](auto id) { cancel(id); },
          .hasLeaseGrant = [this](const std::string &id) {
              const auto *entry = find(id);
              return entry && entry->enabled && containsStr(entry->manifest.status.granted, "lease");
          },
          .requiresConnection = [this](const std::string &id) {
              return q->extensionUsesConnections(id);
          },
          .hasConnection = [this](const std::string &id) {
              const auto *entry = find(id);
              if (!entry) return false;
              if (entry->binding) return true;
              const auto *row = currentConnection(*entry);
              return row && row->fingerprint == entry->manifest.fingerprint;
          },
          .activeConnection = [this](const std::string &id) -> std::optional<ExtensionConnectionRef> {
              const auto *entry = find(id);
              return entry && entry->binding ? entry->binding : std::nullopt;
          },
          .processGeneration = [this](const std::string &id) -> std::uint64_t {
              const auto *entry = find(id);
              return entry ? entry->generation : 0;
          },
          .prefetchLimits = [this](const std::string &id) -> MediaResolver::PrefetchLimits {
              const auto *entry = find(id);
              if (!entry || !containsStr(entry->manifest.negotiatedFeatures, ExtensionProtocol::prefetch)) return {0, 0};
              const auto &cap = entry->manifest.status.streamingCapacity;
              return {cap.maxPrefetchDepth, cap.minSpeculativeResolveIntervalMs};
          },
          .canAdmitPlayback = [this](const std::string &id, std::string *errorOut) {
              return canAdmitReportablePlayback(id, errorOut);
          },
          .requiresPlaybackAdmission = [this](const Track &track) {
              const auto route = q->serviceRouting()->routeTrack(track);
              return reportable(find(route.extensionId));
          },
          .admitPlayback = [this](const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done) {
              appendReport(event, std::move(done));
          },
          .sourceIsCurrent = [this](const PlayableSource &source) {
              const auto *entry = find(source.extensionId);
              if (!entry || !live(*entry, source.processGeneration) || entry->opening || entry->removing) return false;
              const auto scope = source.connectionId.empty() ? std::nullopt
                  : std::optional{ExtensionConnectionRef{source.connectionId, source.connectionGeneration}};
              if (entry->binding != scope) return false;
              if (!source.lease.valid()) return true;
              const auto held = entry->leases.find(source.lease.leaseId);
              return held != entry->leases.end() && held->second.occurrenceId == source.lease.occurrenceId;
          },
          .registerLease = [this](const MediaLease &lease) { return registerLease(lease); },
          .promoteSource = [this](const PlayableSource &source) {
              auto *entry = find(source.extensionId);
              if (!entry || !live(*entry, source.processGeneration)) return false;
              const auto &lease = source.lease;
              const std::string leaseIdQ = lease.leaseId;
              if (lease.valid()) {
                  auto held = entry->leases.find(leaseIdQ);
                  if (held == entry->leases.end() || held->second.occurrenceId != lease.occurrenceId
                      || held->second.connectionId != lease.connectionId || held->second.connectionGeneration != lease.connectionGeneration)
                      return false;
                  held->second.speculative = false;
              }
              const std::string connIdQ = source.connectionId;
              const std::string occIdQ = source.queueOccurrenceId;
              for (auto &[resId, read] : entry->readReservations) {
                  if (read.account == connIdQ && read.occurrence == occIdQ
                      && read.leaseId == leaseIdQ && read.generation == source.processGeneration)
                      read.speculative = false;
              }
              return true;
          },
          .releaseLease = [this](const MediaLease &lease) { releaseLease(lease); },
          .checkLease = [this](const MediaLease &lease, MediaResolver::CheckDone done) {
              return checkLease(lease, std::move(done));
          },
          .beginRead = [this](const PlayableSource &source, bool speculative) {
              return beginRead(source, speculative);
          },
          .endRead = [this](const std::string &id, std::uint64_t reservation) { endRead(id, reservation); },
          .allowedLocalRoots = [this](const std::string &id) -> std::vector<std::string> {
              if (!find(id)) return {};
              return {
                  joinFsPath(paths.dataRoot, id),
                  joinFsPath(paths.stateRoot, id),
                  joinFsPath(paths.cacheRoot, id),
              };
          },
      }),
      maintenance(*loop), shutdownTimer(*loop), wakeTimer(*loop), credentialRetry(*loop)
{
    const std::string hostStateDir = !paths.outboxPath.empty()
        ? absoluteParentDir(paths.outboxPath)
        : absoluteParentDir(paths.stateRoot);
    settingsRoot = joinFsPath(hostStateDir, std::string("extension-settings"));
    auto discoverDirs = paths.manifestDirs;
    const auto relDirs = releases.directories();
    discoverDirs.insert(discoverDirs.end(), relDirs.begin(), relDirs.end());
    for (auto manifest : ExtensionManifestReader::discover(discoverDirs)) {
        Entry entry;
        entry.manifest = std::move(manifest);
        auto &status = entry.manifest.status;
        entry.approval = readApproval(settings.setting(approvalKey(status.id)));
        if (entry.manifest.valid && !entry.approval.fingerprint.empty())
            approvedPaths.insert_or_assign(status.id, entry.manifest.path);
        entries.emplace(status.id, std::move(entry));
    }
    releaseTimer.setSingleShot(true);
    releaseTimer.onTimeout([this] {
        if (shuttingDown || !q->onlineReleaseChecks()) return;
        releaseTimer.start((23 * 60 + randomBoundedInt(121)) * 60000);
        q->releaseCommand(std::string("check"), {}, [](const auto &) {});
    });
    autoDispatch.setSingleShot(true);
    autoDispatch.onTimeout([this] { dispatchAutoUpdate(); });
    checkingFingerprints = !approvedPaths.empty();
    refreshServiceRouting(false);
    secrets.changed = [this] { q->extensionsChanged(); };
    credentialRetry.setSingleShot(true);
    credentialRetry.setInterval(timing.credentialRetryMs);
    credentialRetry.onTimeout([this] { scheduleCredentialCleanup(); });
    secrets.vaultChanged = [this] {
        if (secrets.vaultState().unlocked) scheduleCredentialCleanup();
        q->secretVaultChanged();
    };
    wakeTimer.setSingleShot(true);
    wakeTimer.onTimeout([this] { serviceWakes(); });
    maintenance.setInterval(timing.maintenanceMs);
    maintenance.onTimeout([this] { tick(); });
    shutdownTimer.onTimeout([this] { checkShutdown(); });
    q->extensionsChanged.connect(alive.token(), [this] {
        refreshServiceRouting(true);
    });
    if (const auto mirror = settings.mirror()) {
        mirror->changed.connect(alive.token(), [this](const std::string &key, const std::string &, bool) {
            if (key.starts_with(ServiceRoutingTable::settingPrefix))
                refreshServiceRouting(true);
        });
    }
    q->extensionsChanged.connect(alive.token(), [this] {
        post([this] {
            for (const auto &route : mapKeys(catalogueRoutes)) advanceCatalogueRoute(route);
            if (!releases.records().empty() && q->onlineReleaseChecks()) {
                for (const auto &[id, entry] : entries) {
                    if (!q->needsCompatibilityReleaseCheck(id, true) || !autoEnabled(id)) incompatibleChecked.erase(id);
                    else if (!incompatibleChecked.contains(id)) {
                        incompatibleChecked.insert(id);
                        pendingChecks.insert(id);
                    }
                }
                scheduleAutoUpdate();
            }
        });
    });
}

bool ExtensionHost::Impl::autoEnabled(const std::string &id) const
{
    return settings.setting("extensions/auto-update/" + id) == "1";
}

bool ExtensionHost::Impl::mediaBusy(const Entry &entry) const
{
    return !entry.mediaResolves.empty() || !entry.leases.empty() || !entry.readReservations.empty()
        || (player != nullptr && playerAlive && player->usesExtensionForPlayback(entry.manifest.status.id));
}

void ExtensionHost::Impl::scheduleAutoUpdate()
{
    if (!releaseBusy && (!pendingChecks.empty() || !pendingUpdates.empty()) && !autoDispatch.isActive())
        autoDispatch.start(0);
}

void ExtensionHost::Impl::dispatchAutoUpdate()
{
    if (releaseBusy || shuttingDown || !q->onlineReleaseChecks() || !initialized || !backlogsLoaded) return;
    std::string id, operation;
    if (!pendingChecks.empty()) {
        id = *pendingChecks.begin();
        pendingChecks.erase(id);
        operation = std::string("check");
    } else {
        for (const auto &candidate : std::as_const(pendingUpdates)) {
            auto *entry = find(candidate);
            if (entry && !mediaBusy(*entry) && !entry->opening && !entry->updating && !entry->removing) {
                id = candidate;
                break;
            }
        }
        if (id.empty()) return;
        pendingUpdates.erase(id);
        operation = std::string("automatic");
    }
    if (!autoEnabled(id)) return scheduleAutoUpdate();
    q->releaseCommand(operation, Json{{"id", id}}, [this](const auto &) { scheduleAutoUpdate(); });
}

bool ExtensionHost::Impl::hasLocalManifestOnDisk(const std::string &id) const
{
    if (const auto it = entries.find(id); it != entries.end()) {
        const auto record = releaseRecordFor(releases, id);
        const bool managed = !record.empty() && it->second.manifest.path == releases.manifest(id, record);
        if (!managed && fsPathExists(it->second.manifest.path))
            return true;
    }
    for (const auto &directory : paths.manifestDirs) {
        if (directory.empty()) continue;
        std::error_code ec;
        const std::filesystem::path dirFs(directory);
        if (!std::filesystem::is_directory(dirFs, ec) || ec) continue;
        if (std::filesystem::exists(dirFs / (id + ".extension.json"), ec) && !ec) return true;
        std::vector<std::filesystem::path> files;
        for (const auto &entry : std::filesystem::directory_iterator(dirFs, ec)) {
            if (ec) break;
            if (!entry.path().filename().string().ends_with(".extension.json")) continue;
            std::error_code regEc;
            if (entry.is_regular_file(regEc) && !regEc) files.push_back(entry.path());
        }
        std::sort(files.begin(), files.end());
        for (const auto &filePath : files) {
            const auto content = muzaiten::native::readFileText(filePath, 1024 * 1024);
            if (!content) continue;
            const auto parsed = muzaiten::native::parseJson(*content);
            if (parsed && parsed->is_object() && muzaiten::native::getString(*parsed, "id") == id) return true;
        }
    }
    return false;
}

void ExtensionHost::Impl::resolveLaunchCompletion(const std::string &id, bool ok, const std::string &code)
{
    if (auto cb = mapTake(pendingLaunchCompletions, id)) cb(ok, code);
}

void ExtensionHost::Impl::finishLaunch(const std::string &id)
{
    auto record = releaseRecordFor(releases, id);
    if (!record.contains("probation")) {
        if (auto *e = find(id)) e->checkingLaunch = false;
        resolveLaunchCompletion(id, true, {});
        return;
    }
    record.erase("probation");
    record.erase("migrate_from");
    record.erase("auto_reason");
    record.erase("review_digest");
    if (!releases.save(id, record)) {
        q->notice(std::string("Could not confirm the updated extension"), 12000);
        if (releaseRecordFor(releases, id) != record) {
            if (auto *e = find(id)) e->checkingLaunch = false;
            resolveLaunchCompletion(id, false, std::string("confirmation_failed"));
            return;
        }
    }
    if (auto *e = find(id)) e->checkingLaunch = false;
    q->extensionsChanged();
    resolveLaunchCompletion(id, true, {});
}

void ExtensionHost::Impl::checkLaunch(const std::string &id, const muzaiten::native::Deadline &deadline)
{
    auto *entry = find(id);
    if (!entry) {
        resolveLaunchCompletion(id, false, std::string("launch_failed"));
        return;
    }
    if (deadline.hasExpired()) return rollbackRelease(id, std::string("handshake_timeout"));
    entry->checkingLaunch = true;
    const auto directory = muzaiten::native::getValue(releaseRecordFor(releases, id), "directory");
    const auto remaining = std::max<std::int64_t>(0, deadline.remainingTimeMs());
    postAfter(std::chrono::milliseconds(remaining), [this, id, directory] {
        auto *current = find(id);
        if (!shuttingDown && current && current->checkingLaunch
            && muzaiten::native::getValue(releaseRecordFor(releases, id), "directory") == directory)
            rollbackRelease(id, std::string("handshake_timeout"));
    });
    const auto *row = currentConnection(*entry);
    if (!start(*entry, row ? std::optional(row->status.ref) : std::nullopt)) {
        rollbackRelease(id, entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate
            ? std::string("compatibility_failed") : std::string("launch_failed"));
    } else if (entry->process && entry->process->ready()) {
        finishLaunch(id);
    } else {
        tick();
        scheduleWakes();
    }
}

// Quitting ends the check of a new release before it can pass or fail. The
// previous release returns at the next start, and the new one may be tried again.
void ExtensionHost::Impl::keepUpdateRetryable()
{
    for (const auto &[id, entry] : entries) {
        auto record = releaseRecordFor(releases, id);
        if (!record.contains("probation") || !record["probation"].is_object()) continue;
        record["probation"]["quit"] = true;
        releases.save(id, record);
    }
}

void ExtensionHost::Impl::rollbackRelease(const std::string &id, const std::string &code)
{
    auto *entry = find(id);
    auto record = releaseRecordFor(releases, id);
    const auto probation = muzaiten::native::getObjectOrEmpty(record, "probation");
    if (!entry || (probation.empty() && !record.contains("restore_approval"))) {
        resolveLaunchCompletion(id, false, code);
        return;
    }
    entry->checkingLaunch = false;
    entry->updating = true;
    entry->enabled = false;
    invalidateSecretBinding(*entry);
    invalidateCatalogue(*entry, std::string("extension_unavailable"));
    clearCheckedProvenance(*entry);
    invalidateSignIn(*entry);
    replaceProcess(*entry, std::string("Restoring the previous extension release"));
    clearBinding(*entry);
    const bool releaseFailed = !muzaiten::native::getBool(probation, "quit", false);
    const bool adoptRollback = muzaiten::native::getBool(probation, "adopt_local", false)
        || muzaiten::native::getBool(record, "restore_adopt_local", false);
    if (!probation.empty()) {
        if (adoptRollback) {
            if (releaseFailed) {
                copyField(record, "failed_version", record, "version");
                record["rollback_reason"] = code;
            }
            copyField(record, "restore_approval", probation, "approval");
            copyField(record, "restore_from", record, "approved_files");
            record["restore_adopt_local"] = true;
            record.erase("probation");
            record.erase("auto_reason");
            record.erase("review_digest");
            record.erase("migrate_from");
            if (!releases.save(id, record)) {
                q->notice(std::string("Could not record failed extension adoption"), 12000);
                if (releaseRecordFor(releases, id) != record) {
                    entry->updating = false;
                    resolveLaunchCompletion(id, false, code);
                    return;
                }
            }
        } else {
            auto previous = muzaiten::native::getObjectOrEmpty(probation, "record");
            copyField(previous, "previous", record, "directory");
            copyField(previous, "previous_digest", record, "installed_digest");
            copyField(previous, "highest", record, "highest");
            copyField(previous, "highest_digest", record, "highest_digest");
            if (releaseFailed) {
                copyField(previous, "failed_version", record, "version");
                previous["rollback_reason"] = code;
            }
            copyField(previous, "restore_approval", probation, "approval");
            copyField(previous, "restore_from", record, "approved_files");
            previous.erase("auto_reason");
            previous.erase("review_digest");
            previous.erase("migrate_from");
            if (!releases.save(id, previous)) {
                q->notice(std::string("Could not reactivate the previous extension release"), 12000);
                if (releaseRecordFor(releases, id) != previous) {
                    entry->updating = false;
                    resolveLaunchCompletion(id, false, code);
                    return;
                }
            }
            record = std::move(previous);
        }
    }
    const auto saved = muzaiten::native::getString(record, "restore_approval");
    const auto approval = readApproval(saved);
    if (!adoptRollback) {
        auto previous = ExtensionManifestReader::read(releases.manifest(id, record), paths.dataRoot);
        const bool incompatible = previous.status.state == ExtensionStatus::State::NeedsUpdate;
        const bool previousFilesOk = incompatible || releases.verifyManagedFiles(id, record);
        if ((!incompatible && (!previous.valid || previous.fingerprint != approval.fingerprint || !previousFilesOk))
            || approval.fingerprint != muzaiten::native::getString(record, "approved_files")) {
            entry->updating = false;
            q->notice(std::string("Previous extension files do not match their approval"), 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        previous.status.outboxBacklog = entry->manifest.status.outboxBacklog;
        previous.status.oldestUnackedMs = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(previous);
    }
    auto restored = [this, id, saved, approval, record, adoptRollback, code](std::string problem) mutable {
        auto *e = find(id);
        if (!e || !problem.empty() || !settings.setSetting(approvalKey(id), saved)) {
            if (e) e->updating = false;
            q->notice(std::string("Could not restore the extension connection approval"), 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        e->approval = approval;
        if (adoptRollback) {
            e->enabled = false;
            e->manifest.status.granted.clear();
            e->manifest.status.state = ExtensionStatus::State::NeedsApproval;
            e->manifest.status.message = std::string("Managed adoption rolled back (") + code + std::string(")");
        } else {
            e->enabled = approval.enabled && e->manifest.valid;
            e->manifest.status.granted = grantFor(e->manifest, approval);
            if (e->enabled) e->manifest.status.state = ExtensionStatus::State::Stopped;
        }
        e->updating = false;
        e->blocked = false;
        e->retryAt = 0;
        e->wakeFailed = false;
        e->crashes.clear();
        e->opening.reset();
        e->reopenRejected = false;
        e->allowAfterRemoval = false;
        record.erase("restore_approval");
        record.erase("restore_from");
        record.erase("restore_adopt_local");
        if (!releases.save(id, record)) {
            q->notice(std::string("Could not confirm extension rollback"), 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        if (!adoptRollback) {
            const auto *row = currentConnection(*e);
            if (e->enabled && row) start(*e, row->status.ref);
        }
        q->extensionsChanged();
        scheduleWakes();
        resolveLaunchCompletion(id, false, code);
    };
    const auto *row = currentConnection(*entry);
    if (!row || row->fingerprint == approval.fingerprint) {
        restored({});
        return;
    }
    if (row->fingerprint != muzaiten::native::getString(record, "restore_from")) {
        entry->updating = false;
        q->notice(std::string("Saved connection does not match the failed release"), 12000);
        resolveLaunchCompletion(id, false, code);
        return;
    }
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    op.extension = id;
    op.fingerprint = row->fingerprint;
    op.newFingerprint = approval.fingerprint;
    op.ref = row->status.ref;
    outbox.connections(std::move(op), [this, id, restored](auto rows, std::string problem) mutable {
        if (problem.empty()) {
            if (auto *e = find(id)) e->connections = std::move(rows);
        }
        restored(problem);
    });
}

// A managed release can run an interpreter or script outside its verified directory.
// Explicit approval pins the current fingerprint in the release record too.
bool ExtensionHost::Impl::pinReleaseApproval(const Entry &entry, const std::string &fingerprint)
{
    const auto &id = entry.manifest.status.id;
    auto record = releaseRecordFor(releases, id);
    if (record.empty() || entry.manifest.path != releases.manifest(id, record)
        || muzaiten::native::getString(record, "approved_files") == fingerprint) return true;
    if (record.contains("probation") || record.contains("restore_approval")) return false;
    record["approved_files"] = fingerprint;
    return releases.save(id, record);
}

void ExtensionHost::Impl::resumeReleaseApprovals()
{
    // Activation records the exact old approval before account migration. A crash can
    // leave either side committed; the migrating update accepts either connection fingerprint.
    for (const auto &[id, entry] : entries) {
        const auto record = releaseRecordFor(releases, id);
        if (record.contains("probation") || record.contains("restore_approval")) {
            rollbackRelease(id, std::string("launch_interrupted"));
            continue;
        }
        const auto previous = muzaiten::native::getString(record, "migrate_from");
        if (previous.empty() || !entry.approval.enabled || previous != entry.approval.fingerprint
            || !entry.manifest.valid || entry.manifest.fingerprint != muzaiten::native::getString(record, "approved_files")
            || entry.manifest.path != releases.manifest(id, record)) continue;
        q->approveUpdate(id, {}, [this](bool ok, const std::string &reason) {
            if (!ok) q->notice(reason, 12000);
        });
    }
}

void ExtensionHost::Impl::startReportStorage()
{
    if (std::exchange(reportStorageStarted, true)) return;
    outbox.initialize([this](bool ok, std::string problem) {
        initialized = ok;
        if (!ok) {
            failStartupStorage(problem);
        } else loadConnections();
    });
}

void ExtensionHost::Impl::loadConnections()
{
    if (!initialized || checkingFingerprints || shuttingDown) return;
    outbox.connections({}, [this](std::vector<ExtensionStoredConnection> rows, std::string code) {
        if (!code.empty()) {
            initialized = false;
            failStartupStorage(std::string("Extension connection storage could not be opened"));
            return;
        }
        storageHealthy = true;
        for (auto &row : rows) getOrRecordMissing(row.extension).connections.push_back(std::move(row));
        std::map<std::string, std::string> connectedPaths;
        for (const auto &[id, entry] : entries) {
            const auto *conn = currentConnection(entry);
            if (entry.manifest.valid && entry.manifest.fingerprint.empty()
                && conn && !conn->fingerprint.empty() && !entry.manifest.path.empty()) {
                connectedPaths.insert_or_assign(id, entry.manifest.path);
            }
        }
        if (!connectedPaths.empty()) {
            ++approvalRunning;
            using Results = std::map<std::string, ExtensionManifest>;
            muzaiten::native::ThreadPool::global().submitTo(
                *loop,
                alive.token(),
                [pathsById = std::move(connectedPaths), dataRoot = paths.dataRoot] {
                    Results results;
                    for (const auto &[id, path] : pathsById)
                        results.insert_or_assign(id, ExtensionManifestReader::read(path, dataRoot));
                    return results;
                },
                [this](Results results) {
                    --approvalRunning;
                    if (shuttingDown) {
                        checkShutdown();
                        return;
                    }
                    for (auto &[id, manifest] : results) {
                        auto *entry = find(id);
                        if (!entry || manifest.status.id != id) continue;
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        entry->manifest.status.granted = grantFor(entry->manifest, entry->approval);
                        const auto *conn = currentConnection(*entry);
                        if (entry->manifest.valid && !entry->manifest.fingerprint.empty()
                            && conn && !conn->fingerprint.empty() && conn->fingerprint != entry->manifest.fingerprint) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message =
                                std::string("Local extension files changed since approval. Approve changes to keep your saved account.");
                        }
                    }
                    q->extensionsChanged();
                });
        }
        refresh();
        scheduleCredentialCleanup();
    });
}

void ExtensionHost::Impl::scheduleCredentialCleanup()
{
    if (shuttingDown || !storageHealthy) return;
    if (cleanupRunning) { cleanupRequested = true; return; }
    credentialRetry.stop();
    for (const auto &[id, entry] : entries) {
        for (const auto &row : entry.connections) {
            if (row.legacyCredentials && entry.manifest.valid
                && (entry.manifest.fingerprint == row.credentialFingerprint
                    || std::ranges::any_of(entry.manifest.secretSlots, [&](const std::string &name) {
                        return !containsStr(row.legacySlotNames, name);
                    })))
                cleanupQueue.push_back({id, row.status.ref, std::nullopt});
            if (row.status.retired)
                for (const auto &slot : row.credentials) cleanupQueue.push_back({id, row.status.ref, slot});
        }
    }
    if (cleanupQueue.empty()) return;
    cleanupFailures.clear();
    cleanupRunning = true;
    post([this] { nextCredentialCleanup(); });
}

void ExtensionHost::Impl::nextCredentialCleanup()
{
    if (shuttingDown) return;
    if (cleanupQueue.empty()) {
        cleanupRunning = false;
        for (auto &[id, entry] : entries) {
            if (!entry.cleanupError.empty() && !cleanupFailures.contains(id)) {
                entry.cleanupError.clear();
                q->extensionsChanged();
            }
        }
        if (std::exchange(cleanupRequested, false)) scheduleCredentialCleanup();
        return;
    }
    const auto item = std::move(cleanupQueue.front());
    cleanupQueue.pop_front();
    const auto *entry = find(item.extension);
    const auto it = std::ranges::find_if(entry->connections, [&](const auto &row) {
        return row.status.ref == item.connection;
    });
    const auto next = [this] { post([this] { nextCredentialCleanup(); }); };
    if (it == entry->connections.end()
        || (item.slot && (!it->status.retired
            || std::ranges::find(it->credentials, *item.slot) == it->credentials.end()))) {
        next();
        return;
    }
    ExtensionConnectionOperation op;
    op.extension = item.extension;
    op.fingerprint = it->fingerprint;
    op.ref = it->status.ref;
    const auto failed = [this, id = item.extension](std::string reason) {
        cleanupFailures.insert(id);
        find(id)->cleanupError = std::move(reason);
        credentialRetry.start();
        q->extensionsChanged();
    };
    const auto saved = [this, item, next, failed](auto rows, std::string code) {
        if (code.empty()) {
            find(item.extension)->connections = std::move(rows);
            if (!item.slot) cleanupRequested = true;
            q->extensionsChanged();
        } else failed(std::string("Credential cleanup could not be recorded"));
        next();
    };
    if (!item.slot) {
        op.kind = ExtensionConnectionOperation::Kind::IndexLegacyCredentials;
        op.completeLegacyIndex = entry->manifest.fingerprint == it->credentialFingerprint;
        for (const auto &name : entry->manifest.secretSlots) {
            if (containsStr(it->legacySlotNames, name)) continue;
            for (const auto backend : {ExtensionSecretBackend::SessionMemory, ExtensionSecretBackend::Passphrase,
                                       ExtensionSecretBackend::Keyring})
                op.credentials.push_back({it->credentialFingerprint, name, backend});
        }
        outbox.connections(std::move(op), saved);
        return;
    }
    const auto &slot = *item.slot;
    op.kind = ExtensionConnectionOperation::Kind::ForgetCredential;
    op.credentials.push_back(slot);
    secrets.discard(item.extension, slot.fingerprint, item.connection.id,
        slot.name, slot.backend,
        [this, op = std::move(op), saved, next, failed, backend = slot.backend](ExtensionSecrets::Result result, std::string_view) mutable {
            if (result == ExtensionSecrets::Result::Ok || result == ExtensionSecrets::Result::Missing)
                outbox.connections(std::move(op), saved);
            else {
                failed("Credential deletion pending in " + extensionSecretBackendName(backend)
                    + (result == ExtensionSecrets::Result::Locked ? " (locked)" : ""));
                next();
            }
        });
}

void ExtensionHost::Impl::failStartupStorage(const std::string &problem)
{
    if (checkingFingerprints) {
        startupStorageError = problem;
        return;
    }
    connectionStorage = ServiceRoutingTable::ConnectionStorage::Unavailable;
    storageFailure(problem);
}

void ExtensionHost::Impl::verifyApprovals()
{
    if (approvedPaths.empty()) return;
    StartupTiming::mark("approval_checks_scheduled");
    ++approvalRunning;
    struct ApprovalCheckInput {
        std::string path;
        Json release = Json::object();
        bool checkManaged = false;
    };
    struct ApprovalCheckOutput {
        ExtensionManifest manifest;
        bool managedTampered = false;
    };
    std::map<std::string, ApprovalCheckInput> inputs;
    const auto pathsById = std::exchange(approvedPaths, {});
    for (const auto &[id, path] : pathsById) {
        const auto release = releaseRecordFor(releases, id);
        const bool checkManaged = !release.empty()
            && path == releases.manifest(id, release)
            && !release.contains("probation") && !release.contains("restore_approval");
        inputs.insert_or_assign(id, ApprovalCheckInput{path, release, checkManaged});
    }
    using Results = std::map<std::string, ApprovalCheckOutput>;
    muzaiten::native::ThreadPool::global().submitTo(
        *loop,
        alive.token(),
        [inputs = std::move(inputs), managedRoot = releases.root(), dataRoot = paths.dataRoot] {
            Results results;
            for (const auto &[id, input] : inputs) {
                auto manifest = ExtensionManifestReader::read(input.path, dataRoot);
                const bool tampered = manifest.valid && input.checkManaged
                    && !ExtensionReleaseStore::verifyManagedFilesInRoot(managedRoot, id, input.release);
                results.insert_or_assign(id, ApprovalCheckOutput{std::move(manifest), tampered});
            }
            return results;
        },
        [this](Results results) {
            --approvalRunning;
            if (shuttingDown) {
                checkShutdown();
                return;
            }
            for (auto &[id, output] : results) {
                auto &entry = entries.at(id);
                auto &manifest = output.manifest;
                if (manifest.status.id != id) {
                    entry.manifest.valid = false;
                    entry.manifest.status.state = ExtensionStatus::State::Refused;
                    entry.manifest.status.lastError = entry.manifest.status.message =
                        std::string("Extension identifier changed during discovery");
                    continue;
                }
                entry.manifest = std::move(manifest);
                if (entry.manifest.valid && entry.approval.fingerprint == entry.manifest.fingerprint
                    && entry.approval.requested.empty()) {
                    auto enriched = entry.approval;
                    enriched.requested = requestedCapabilities(entry.manifest.status);
                    enriched.version = entry.manifest.status.version;
                    if (enriched.legacy) enriched.capabilities = entry.manifest.status.capabilities;
                    enriched.legacy = false;
                    if (saveApproval(settings, id, enriched)) entry.approval = std::move(enriched);
                }
                entry.enabled = entry.approval.enabled && entry.manifest.valid;
                auto &status = entry.manifest.status;
                status.granted = grantFor(entry.manifest, entry.approval);
                if (output.managedTampered) {
                    status.granted.clear();
                    status.state = ExtensionStatus::State::NeedsApproval;
                    status.message = std::string("Managed files changed. Install a verified release again.");
                } else if (entry.enabled) {
                    status.state = entry.approval.fingerprint == entry.manifest.fingerprint
                        ? ExtensionStatus::State::Stopped : ExtensionStatus::State::NeedsApproval;
                }
            }
            checkingFingerprints = false;
            if (!startupStorageError.empty())
                return failStartupStorage(std::exchange(startupStorageError, {}));
            q->extensionsChanged();
            loadConnections();
        });
}

ExtensionHost::Impl::Entry *ExtensionHost::Impl::find(const std::string &id)
{
    const auto it = entries.find(id);
    return it == entries.end() ? nullptr : &it->second;
}

std::shared_ptr<const ServiceRoutingTable> ExtensionHost::Impl::buildRoutingTable() const
{
    std::vector<ExtensionRouteEntry> rows;
    rows.reserve(entries.size());
    std::unordered_set<std::string> allServices;
    for (const auto &[id, entry] : entries) {
        const auto &status = entry.manifest.status;
        ExtensionRouteEntry row;
        row.id = status.id;
        row.name = status.name;
        row.valid = entry.manifest.valid;
        row.enabled = entry.enabled && entry.manifest.valid && !entry.manifest.fingerprint.empty()
            && entry.approval.fingerprint == entry.manifest.fingerprint;
        row.declaresMediaResolve = containsStr(status.capabilities, "media.resolve")
            || containsStr(status.availableOptional, "media.resolve");
        row.grantedMediaResolve = row.enabled && containsStr(status.granted, "media.resolve");
        row.declaresConnections = containsStr(status.capabilities, "connections")
            || containsStr(status.optionalCapabilities, "connections")
            || containsStr(entry.approval.capabilities, "connections");
        row.usesConnections = row.enabled && containsStr(status.granted, "connections");
        row.reportsPlayback = row.enabled && reportable(&entry);
        row.retryingHello = entry.helloRetries != 0;
        const auto mediaReadiness = explicitCapabilityReadiness(entry, std::string("media.resolve"));
        row.accountAuthExpired = !entry.accountErrors.empty()
            || (mediaReadiness && mediaReadiness->state == ExtensionReadiness::State::NeedsSignIn);
        row.services.reserve(status.services.size());
        for (const std::string &svc : status.services) row.services.push_back(svc);
        row.serviceItems.assign(status.serviceItems.begin(), status.serviceItems.end());
        const ExtensionStoredConnection *activeConn = nullptr;
        if (row.enabled && connectionStorage == ServiceRoutingTable::ConnectionStorage::Loaded && !entry.removing) {
            if (entry.binding && !entry.binding->id.empty()) {
                row.activeConnectionId = entry.binding->id;
                for (const auto &conn : entry.connections) {
                    if (conn.status.ref.id == entry.binding->id) {
                        activeConn = &conn;
                        break;
                    }
                }
            } else if (!entry.reopenRejected) {
                if (const auto *conn = currentConnection(entry);
                    conn && conn->fingerprint == entry.manifest.fingerprint && !conn->status.ref.id.empty()) {
                    row.activeConnectionId = conn->status.ref.id;
                    activeConn = conn;
                }
            }
        }
        for (const auto &conn : entry.connections) {
            if (!conn.status.ref.id.empty() && !conn.accountHash.empty()) {
                const std::string accountHex = muzaiten::native::toHex(conn.accountHash);
                row.accountPinsByConnection.insert_or_assign(conn.status.ref.id, accountHex);
                if (!conn.removed) row.connectedAccountIds.push_back(accountHex);
            }
        }
        std::ranges::sort(row.connectedAccountIds);
        row.connectedAccountIds.erase(std::ranges::unique(row.connectedAccountIds).begin(),
                                      row.connectedAccountIds.end());
        if (activeConn && !activeConn->accountHash.empty()) {
            row.activeAccountId = muzaiten::native::toHex(activeConn->accountHash);
            std::vector<std::string> accountConnIds;
            for (const auto &conn : entry.connections) {
                if (!conn.status.ref.id.empty() && conn.accountHash == activeConn->accountHash)
                    accountConnIds.push_back(conn.status.ref.id);
            }
            std::ranges::sort(accountConnIds);
            accountConnIds.erase(std::ranges::unique(accountConnIds).begin(), accountConnIds.end());
            row.activeAccountConnectionIds = std::move(accountConnIds);
        }
        for (const std::string &svc : row.services) allServices.insert(svc);
        rows.push_back(std::move(row));
    }
    std::unordered_map<std::string, std::string> preferred;
    if (const auto mirror = settings.mirror()) {
        for (const std::string &key : mirror->settingKeys(ServiceRoutingTable::settingPrefix)) {
            const std::string svc = key.substr(ServiceRoutingTable::settingPrefix.size());
            const std::string val = std::string(muzaiten::native::trim(settings.setting(key)));
            if (!svc.empty() && !val.empty()) preferred.insert_or_assign(svc, val);
        }
    } else {
        for (const std::string &svc : allServices) {
            const std::string val = std::string(muzaiten::native::trim(settings.setting(ServiceRoutingTable::settingPrefix + svc)));
            if (!val.empty()) preferred.insert_or_assign(svc, val);
        }
    }
    return ServiceRoutingTable::build(std::move(rows), std::move(preferred), connectionStorage, checkingFingerprints);
}

void ExtensionHost::Impl::refreshServiceRouting(bool notify)
{
    auto next = buildRoutingTable();
    if (!routingTable || *next != *routingTable) {
        routingTable = std::move(next);
        if (notify) q->serviceRoutingChanged(routingTable);
    }
}

ExtensionHost::Impl::Entry &ExtensionHost::Impl::getOrRecordMissing(const std::string &id)
{
    if (auto *entry = find(id)) return *entry;
    Entry missing;
    missing.manifest.status.id = missing.manifest.status.name = id;
    missing.manifest.status.state = ExtensionStatus::State::Refused;
    missing.manifest.status.message = std::string("Extension is uninstalled; its local records are retained");
    return entries.emplace(id, std::move(missing)).first->second;
}

const ExtensionStoredConnection *ExtensionHost::Impl::currentConnection(const Entry &entry)
{
    for (const auto &row : entry.connections) if (!row.status.retired) return &row;
    return nullptr;
}

bool ExtensionHost::Impl::live(const Entry &entry, std::uint64_t generation)
{
    return entry.enabled && entry.generation == generation && entry.process && entry.process->ready();
}

bool ExtensionHost::Impl::signInSlotAvailable() const
{
    return static_cast<std::size_t>(std::ranges::count_if(entries, [](const auto &pair) {
        return pair.second.signIn && pair.second.signIn->active();
    })) < maxConcurrentSignIns;
}

bool ExtensionHost::Impl::signInAvailable(const Entry &entry) const
{
    const auto &status = entry.manifest.status;
    if (!backlogsLoaded || shuttingDown || !live(entry, entry.generation) || entry.blocked || !entry.binding
        || entry.opening || entry.removing || !containsStr(status.granted, ExtensionSignIn::capability)) return false;
    const ExtensionReadiness *global = nullptr;
    for (const auto &readiness : status.readiness) {
        if (readiness.capability != ExtensionSignIn::capability) continue;
        if (readiness.connection == entry.binding) return readiness.state != ExtensionReadiness::State::Unavailable;
        if (!readiness.connection) global = &readiness;
    }
    return !global || global->state != ExtensionReadiness::State::Unavailable;
}

void ExtensionHost::Impl::invalidateSignIn(Entry &entry, bool deliver)
{
    if (entry.signIn) entry.signIn->end(ExtensionSignIn::State::Invalidated, deliver);
}

ExtensionAuth *ExtensionHost::Impl::ownedSignIn(const std::string &id, const std::string &owner)
{
    auto *entry = find(id);
    return entry && entry->signIn && entry->signIn->ownedBy(owner) ? entry->signIn.get() : nullptr;
}

void ExtensionHost::Impl::invalidateSecretBinding(Entry &entry)
{
    if (entry.secretBinding) *entry.secretBinding = false;
    entry.secretBinding.reset();
}

std::int64_t ExtensionHost::Impl::monotonicNow() const
{
    if (timing.monotonicClock) return timing.monotonicClock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void ExtensionHost::Impl::clearLibraryCursors(Entry &entry)
{
    if (entry.libraryRead) entry.libraryRead->cancel();
    entry.libraryCursors.clear();
    entry.libraryCursorOrder.clear();
}

void ExtensionHost::Impl::failPendingScoped(Entry &entry, const std::string &code, const std::string &message)
{
    if (entry.pendingScoped.empty()) return;
    auto queued = std::exchange(entry.pendingScoped, {});
    for (auto &req : queued) {
        requests.erase(req.id);
        post([id = req.id, code = code, message = message, done = std::move(req.done)]() mutable {
            if (done) done({id, 0, Async::Status::Failed, {}, {std::move(code), std::move(message)}});
        });
    }
    syncMaintenanceTimer();
}

void ExtensionHost::Impl::failIdleMediaRequests(Entry &entry, const std::string &code, const std::string &message)
{
    entry.idleStopping = false;
    auto waiting = std::exchange(entry.idleMediaRequests, {});
    for (auto &req : waiting) {
        if (!requests.erase(req.id)) continue;
        endForegroundMediaResolve(entry, req.id);
        post([id = req.id, code = code, message = message, done = std::move(req.done)]() mutable {
            if (done) done({id, 0, Async::Status::Failed, {}, {std::move(code), std::move(message)}});
        });
    }
}

void ExtensionHost::Impl::replaceProcess(Entry &entry, const std::string &failMessage)
{
    entry.helloRetries = 0;
    failPendingScoped(entry, std::string("extension_unavailable"), failMessage);
    failIdleMediaRequests(entry, std::string("extension_unavailable"), failMessage);
    failPendingTrackThumbs(entry.manifest.status.id);
    entry.artworkRoot.reset();
    entry.speculativeResolves.clear();
    entry.deliveredSettings.reset();
    if (entry.process) {
        ++entry.generation;
        entry.process->stop();
        auto dead = std::move(entry.process);
        loop->post([dead = std::move(dead)]() mutable { dead.reset(); });
    }
    clearForegroundMediaResolves(entry);
}

Json ExtensionHost::Impl::effectiveSettingsFor(const Entry &entry) const
{
    if (entry.manifest.status.settings.empty()) return Json::object();
    const Json stored = ExtensionSettings::loadStoredValues(settingsRoot, entry.manifest.status.id);
    return ExtensionSettings::effectiveValues(entry.manifest.status.settings, stored);
}

bool ExtensionHost::Impl::restartRequiredFor(const Entry &entry, const Json &effective) const
{
    return entry.process && entry.process->running() && !entry.process->stopping()
        && entry.deliveredSettings.has_value() && *entry.deliveredSettings != effective;
}

void ExtensionHost::Impl::flushPendingScoped(Entry &entry)
{
    if (entry.pendingScoped.empty() || !entry.binding || !entry.process || !entry.process->ready()) return;
    auto queued = std::exchange(entry.pendingScoped, {});
    const auto context = entry.binding->toJson();
    const std::int64_t scopedNowMs = monotonicNow();
    const std::int64_t wallNowMs = now();
    for (auto &req : queued) {
        if (req.generation != entry.generation || req.connection.id != entry.binding->id) {
            requests.erase(req.id);
            post([id = req.id, done = std::move(req.done)]() mutable {
                if (done) done({id, 0, Async::Status::Failed, {},
                                {"stale_connection", "Extension connection changed"}});
            });
            continue;
        }
        const std::int64_t remaining = req.deadlineMs - scopedNowMs;
        if (remaining <= 0) {
            requests.erase(req.id);
            post([id = req.id, done = std::move(req.done)]() mutable {
                if (done) done({id, 0, Async::Status::Failed, {},
                                {"timeout", "Extension connection did not open in time"}});
            });
            continue;
        }
        for (auto it = context.begin(); it != context.end(); ++it) req.params[it.key()] = it.value();
        entry.idleSince = wallNowMs;
        const auto reqId = req.id;
        const int timeoutMs = static_cast<int>(std::min<std::int64_t>(remaining, std::numeric_limits<int>::max()));
        entry.process->request(reqId, req.method, req.params, timeoutMs,
            [this, reqId, done = std::move(req.done)](auto result) mutable {
                requests.erase(reqId);
                if (done) done(std::move(result));
            }, req.timingAttempt);
    }
    syncMaintenanceTimer();
}

bool ExtensionHost::Impl::reportable(const Entry *entry)
{
    return entry && (containsStr(entry->manifest.status.capabilities, "playback.report")
        || (!entry->manifest.fingerprint.empty() && entry->approval.fingerprint == entry->manifest.fingerprint
            && containsStr(entry->approval.capabilities, "playback.report")));
}

bool ExtensionHost::Impl::canAdmitReportablePlayback(const std::string &extensionId, std::string *errorOut) const
{
    const auto it = entries.find(extensionId);
    if (it == entries.end() || !reportable(&it->second)) return true;
    if (!storageHealthy || !initialized || outboxClosed || shuttingDown) {
        if (errorOut) *errorOut = std::string("Extension report storage is unavailable");
        return false;
    }
    return true;
}

void ExtensionHost::Impl::appendReport(const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done)
{
    const auto ref = MediaRef::fromUri(event.trackPath);
    const std::string extIdQ = ref ? ref->extensionId : std::string{};
    auto *entry = ref ? find(extIdQ) : nullptr;
    if (!reportable(entry)) {
        if (done) done(true, {});
        return;
    }
    std::string problem;
    if (!initialized || outboxClosing || (done && !canAdmitReportablePlayback(extIdQ, &problem))) {
        if (done) done(false, problem);
        return;
    }
    auto data = event.toJson();
    data["item"] = ref->item;
    data.erase("track_path");
    data.erase("media_uri");
    if (data.contains("error")) data["error"] = sanitizeReportErrorCode(event.error);
    if (muzaiten::native::dumpJson(event.reportContext).size() > 4096
        || !validReportContextValue(event.reportContext)) {
        problem = std::string("Extension report context is invalid or exceeds its limit");
        storageFailure(problem);
        if (done) done(false, problem);
        return;
    }
    if (!done) {
        entry->pendingReportAppends.push_back(Entry::PendingReportAppend{std::move(data)});
        if (!shuttingDown) entry->shutdownReportAppendFailed = false;
        syncMaintenanceTimer();
        if (!entry->reportAppendInFlight
            && (!entry->reportAppendRetrying || monotonicNow() >= entry->nextReportAppendRetryMs)) {
            dispatchNextReportAppend(extIdQ);
        }
        return;
    }
    ++entry->pendingWrites;
    // A failed prospective start has no played event to preserve. The ordinary
    // end-of-stream start still needs its own successful outbox commit.
    outbox.append(extIdQ, data,
        [this, id = extIdQ, prospective = event.prospectiveStart && bool(done),
         done = std::move(done)](bool ok, std::string appendError) mutable {
            auto *current = find(id);
            if (current) --current->pendingWrites;
            if (ok) {
                if (current) {
                    ++current->manifest.status.outboxBacklog;
                    if (current->manifest.status.oldestUnackedMs == 0)
                        current->manifest.status.oldestUnackedMs = now();
                    syncMaintenanceTimer();
                }
                if (!shuttingDown) refresh();
                // Only the committed, classified backlog may wake a sleeping helper.
                if (current && (shutdownDraining || !shuttingDown)) deliver(id);
            } else if (!prospective) {
                storageFailure(appendError);
            }
            if (shuttingDown) checkShutdown();
            if (done) {
                if (ok && (!storageHealthy || shuttingDown)) {
                    // The start committed but the admission was superseded.
                    // Its terminal report still belongs in the local outbox.
                    done(true, "Extension report storage is unavailable");
                } else {
                    done(ok, appendError);
                }
            }
        });
}

void ExtensionHost::Impl::dispatchNextReportAppend(const std::string &id)
{
    auto *entry = find(id);
    if (!entry || !initialized || outboxClosing || outboxClosed
        || entry->reportAppendInFlight || entry->pendingReportAppends.empty())
        return;
    if (shuttingDown && entry->shutdownReportAppendFailed)
        return;
    entry->reportAppendInFlight = true;
    const Json data = entry->pendingReportAppends.front().data;
    outbox.append(id, data, [this, id](bool ok, std::string appendError) mutable {
        auto *current = find(id);
        if (!current) {
            if (shuttingDown) checkShutdown();
            return;
        }
        current->reportAppendInFlight = false;
        if (ok) {
            if (!current->pendingReportAppends.empty())
                current->pendingReportAppends.erase(current->pendingReportAppends.begin());
            const bool wasRetrying = current->reportAppendRetrying;
            current->reportAppendFailures = 0;
            current->nextReportAppendRetryMs = 0;
            ++current->manifest.status.outboxBacklog;
            if (current->manifest.status.oldestUnackedMs == 0)
                current->manifest.status.oldestUnackedMs = now();
            if (!current->pendingReportAppends.empty()) {
                dispatchNextReportAppend(id);
                if (!shuttingDown && storageHealthy) {
                    refresh();
                    deliver(id);
                }
            } else {
                current->reportAppendRetrying = false;
                if (wasRetrying && !storageHealthy) {
                    recoverStorageHealth();
                } else {
                    if (!shuttingDown) refresh();
                    if (shutdownDraining || !shuttingDown) deliver(id);
                }
            }
            syncMaintenanceTimer();
        } else {
            const bool firstFailure = !current->reportAppendRetrying;
            current->reportAppendRetrying = true;
            ++current->reportAppendFailures;
            current->nextReportAppendRetryMs = monotonicNow() + storageRetryDelayMs(current->reportAppendFailures);
            if (shuttingDown) {
                current->shutdownReportAppendFailed = true;
                shutdownStorageClean = false;
            }
            if (storageHealthy || firstFailure || storageError != appendError)
                storageFailure(appendError);
            syncMaintenanceTimer();
        }
        if (shuttingDown) checkShutdown();
    });
}

std::int64_t ExtensionHost::Impl::storageRetryDelayMs(int failures) const
{
    const std::int64_t baseMs = std::max<std::int64_t>(1, timing.maintenanceMs);
    const int shift = std::clamp(failures - 1, 0, 4);
    return std::min<std::int64_t>(baseMs << shift, std::max<std::int64_t>(baseMs, 15000));
}

// A queued report proves recovery when its own retry succeeds. Every other
// failed write or read leaves nothing to retry, so the store is asked directly.
void ExtensionHost::Impl::checkStorage()
{
    if (!initialized || outboxClosing || outboxClosed || shuttingDown || storageHealthy || storageCheckRunning
        || monotonicNow() < nextStorageCheckMs
        || std::ranges::any_of(entries, [](const auto &kv) { return kv.second.reportAppendRetrying; })) return;
    storageCheckRunning = true;
    outbox.checkWritable([this](bool ok, std::string) {
        storageCheckRunning = false;
        if (ok) recoverStorageHealth();
        else nextStorageCheckMs = monotonicNow() + storageRetryDelayMs(++storageCheckFailures);
        syncMaintenanceTimer();
    });
}

void ExtensionHost::Impl::recoverStorageHealth()
{
    if (!initialized || outboxClosing || outboxClosed || storageHealthy) return;
    if (shuttingDown && !shutdownDraining) return;
    if (std::ranges::any_of(entries, [](const auto &kv) { return kv.second.reportAppendRetrying; })) return;
    const std::string previousError = std::exchange(storageError, {});
    if (error == previousError) error.clear();
    for (auto &[id, entry] : entries) {
        if (entry.manifest.status.lastError == previousError)
            entry.manifest.status.lastError.clear();
        entry.wakeFailed = false;
    }
    storageHealthy = true;
    storageRecoveredMs = monotonicNow();
    if (!shuttingDown) {
        q->extensionsChanged();
        refresh();
        scheduleCredentialCleanup();
        scheduleWakes();
    }
    for (auto &[id, entry] : entries) {
        if (entry.ackWanted > entry.lastAck && !entry.ackWriting
            && entry.process && entry.process->ready()) {
            writeAck(id, entry.generation);
        } else if (shutdownDraining || !shuttingDown) {
            deliver(id);
        }
    }
}

void ExtensionHost::Impl::resetDelivery(Entry &entry)
{
    ++entry.deliveryEpoch;
    for (const auto &[seq, _] : entry.delivered) entry.retiredDelivery.insert(seq);
    entry.retiredDelivery.insert(entry.acknowledgedDelivered.begin(), entry.acknowledgedDelivered.end());
    while (entry.retiredDelivery.size() > 512)
        entry.retiredDelivery.erase(std::min_element(entry.retiredDelivery.begin(), entry.retiredDelivery.end()));
    entry.delivered.clear();
    entry.acknowledgedDelivered.clear();
    entry.lastSent = entry.lastAck = entry.ackWanted = 0;
    entry.fetching = entry.ackWriting = false;
}

void ExtensionHost::Impl::retireReportGroup(Entry &entry, const ExtensionReportGroup &group, bool retry)
{
    // Keep the other destination's outstanding receipts in the cumulative
    // acknowledgement window. A retry revisits only the selected sequences.
    for (auto it = entry.delivered.begin(); it != entry.delivered.end();) {
        if (it->second == group.connection && it->first <= group.lastSequence) {
            entry.retiredDelivery.insert(it->first);
            if (retry) entry.lastSent = std::min(entry.lastSent, it->first - 1);
            it = entry.delivered.erase(it);
        } else ++it;
    }
    while (entry.retiredDelivery.size() > 512)
        entry.retiredDelivery.erase(std::min_element(entry.retiredDelivery.begin(), entry.retiredDelivery.end()));
}

void ExtensionHost::Impl::clearBinding(Entry &entry, const std::string &leaseReason)
{
    const bool hadBinding = entry.binding.has_value();
    const std::string previousConnectionId = entry.binding ? entry.binding->id : std::string{};
    invalidateCatalogue(entry, std::string("stale_connection"));
    invalidateSignIn(entry, false);
    invalidateSecretBinding(entry);
    clearLibraryCursors(entry);
    resetDelivery(entry);
    entry.binding.reset();
    entry.accountLabel.clear();
    entry.accountHandle.clear();
    entry.accountAvatar.reset();
    entry.listedAccountAvatars.clear();
    retireUnauthorizedAccountAvatars(entry);
    entry.activeWork = 0;
    entry.manifest.status.readiness.erase(
        std::remove_if(entry.manifest.status.readiness.begin(), entry.manifest.status.readiness.end(),
            [](const auto &status) { return status.connection.has_value(); }),
        entry.manifest.status.readiness.end());
    if (hadBinding || !entry.leases.empty()) {
        const bool extensionWide = leaseReason == std::string("extension_disabled")
            || leaseReason == std::string("extension_exited");
        invalidateLeases(entry, {}, leaseReason, extensionWide ? std::string{} : previousConnectionId);
    }
}

void ExtensionHost::Impl::invalidateBinding(Entry &entry, const std::string &leaseReason)
{
    const auto previous = entry.binding;
    clearBinding(entry, leaseReason);
    if (previous && entry.process) entry.process->retireConnection(*previous);
}

bool ExtensionHost::Impl::currentSecretBinding(const Entry &entry, std::uint64_t generation, const ExtensionConnectionRef &ref) const
{
    const auto *row = currentConnection(entry);
    return !shuttingDown && live(entry, generation) && !entry.opening && !entry.removing && !entry.updating && !entry.blocked
        && entry.binding == ref && row && row->status.ref == ref && row->fingerprint == entry.approval.fingerprint
        && entry.approval.enabled && entry.approval.fingerprint == entry.manifest.fingerprint
        && containsStr(entry.manifest.status.granted, ExtensionSecrets::capability);
}

void ExtensionHost::Impl::recordCredentials(const ExtensionStoredConnection &row, const std::vector<std::string> &names,
                       ExtensionSecretBackend backend, std::function<void(bool)> done)
{
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::RegisterCredentials;
    op.extension = row.extension;
    op.fingerprint = row.fingerprint;
    op.ref = row.status.ref;
    for (const auto &name : names) {
        ExtensionCredentialSlot slot{row.credentialFingerprint, name, backend};
        if (std::ranges::find(row.credentials, slot) == row.credentials.end()) op.credentials.push_back(slot);
    }
    if (op.credentials.empty()) { done(true); return; }
    outbox.connections(std::move(op), [this, id = row.extension, done = std::move(done)](auto rows, std::string code) {
        if (code.empty()) find(id)->connections = std::move(rows);
        done(code.empty());
    });
}

void ExtensionHost::Impl::requestSecret(Entry &entry, std::uint64_t generation, ExtensionSecrets::Operation operation,
                   const Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                   ExtensionProcess::IncomingReply reply)
{
    if (!containsStr(entry.manifest.status.granted, ExtensionSecrets::capability)) {
        reply({}, std::string("capability_denied"));
        return;
    }
    const auto ref = ExtensionConnectionRef::read(params);
    if (!ref || !currentSecretBinding(entry, generation, *ref)) {
        reply({}, std::string("stale_connection"));
        return;
    }
    const auto slot = muzaiten::native::getString(params, "slot");
    const bool put = operation == ExtensionSecrets::Operation::Put;
    if (!params.is_object() || params.size() != (put ? 4u : 3u) || !containsStr(entry.manifest.secretSlots, slot)) {
        reply({}, std::string("invalid_secret_request"));
        return;
    }
    if (!entry.secretBinding) entry.secretBinding = std::make_shared<std::atomic_bool>(true);
    const auto permit = entry.secretBinding;
    const auto *row = currentConnection(entry);
    const auto backend = secrets.status().backend;
    const ExtensionCredentialSlot expectedSlot{row->credentialFingerprint, slot, backend};
    if (std::ranges::find(row->credentials, expectedSlot) == row->credentials.end()) {
        recordCredentials(*row, {slot}, backend,
            [this, id = row->extension, permit, selection = backendRevision, generation, operation, params, incoming, reply = std::move(reply)](bool ok) mutable {
                if (!incoming->active()) return;
                if (!*permit) { reply({}, std::string("stale_connection")); return; }
                if (selection != backendRevision) { reply({}, std::string("canceled")); return; }
                if (!ok) { reply({}, std::string("storage_unavailable")); return; }
                requestSecret(*find(id), generation, operation, params, incoming, std::move(reply));
            });
        return;
    }
    std::string value;
    if (put) {
        const Json *rawValue = muzaiten::native::findField(params, "value");
        const bool isStr = rawValue != nullptr && rawValue->is_string();
        if (isStr) {
            value = rawValue->get_ref<const std::string &>();
        }
        const bool validSecret = isStr && !value.empty() && value.size() <= ExtensionSecrets::maxValueBytes
            && secretText(value).has_value();
        if (!validSecret) {
            ExtensionSecrets::wipe(value);
            reply({}, std::string("invalid_secret_request"));
            return;
        }
    }

    const auto id = entry.manifest.status.id;
    const muzaiten::native::Deadline deadline(incoming->remainingMs());
    secrets.request(id, row->credentialFingerprint, ref->id,
        slot, operation, std::move(value), deadline,
        [incoming, permit] { return *permit && incoming->active(); },
        [this, id, ref = *ref, generation, operation, incoming, permit, reply = std::move(reply)]
        (ExtensionSecrets::Result result, std::string_view bytes) {
            if (!incoming->active()) return;
            const auto *current = find(id);
            if (!current || !*permit || !currentSecretBinding(*current, generation, ref)) {
                reply({}, std::string("stale_connection"));
                return;
            }
            using Result = ExtensionSecrets::Result;
            switch (result) {
            case Result::Missing: reply({}, std::string("secret_missing")); return;
            case Result::Locked: reply({}, std::string("secret_locked")); return;
            case Result::Denied: reply({}, std::string("secret_denied")); return;
            case Result::ReadOnly: reply({}, std::string("storage_read_only")); return;
            case Result::Damaged: reply({}, std::string("storage_damaged")); return;
            case Result::Unsupported: reply({}, std::string("storage_unsupported")); return;
            case Result::AuthenticationFailed: reply({}, std::string("secret_locked")); return;
            case Result::Unavailable:
            case Result::WrongProfile:
            case Result::InvalidPassphrase:
            case Result::VolatileDestination:
            case Result::Conflict: reply({}, std::string("storage_unavailable")); return;
            case Result::Busy: reply({}, std::string("storage_busy")); return;
            case Result::Cancelled: reply({}, std::string("canceled")); return;
            case Result::Ok: break;
            }
            auto response = ref.toJson();
            if (operation == ExtensionSecrets::Operation::Get) {
                if (!secretText(bytes).has_value()) { reply({}, std::string("storage_unavailable")); return; }
                response["value"] = std::string(bytes.data(), static_cast<std::size_t>(bytes.size()));
            }
            reply(std::move(response), {});
        });
}

void ExtensionHost::Impl::requested(const std::string &id, std::uint64_t generation, const std::string &method, const Json &params,
               const std::shared_ptr<ExtensionProcess::Incoming> &incoming, ExtensionProcess::IncomingReply reply)
{
    auto *entry = find(id);
    if (!entry || !live(*entry, generation) || shuttingDown) { reply({}, std::string("extension_unavailable")); return; }
    if (const auto operation = secretMethod(method)) {
        requestSecret(*entry, generation, *operation, params, incoming, std::move(reply));
        return;
    }
    if (method == ExtensionSignIn::capability) {
        if (!containsStr(entry->manifest.status.granted, ExtensionSignIn::capability))
            reply({}, std::string("capability_denied"));
        else if (entry->signIn && (!entry->signIn->active() || ExtensionConnectionRef::read(params) != entry->binding))
            reply({}, std::string("stale_interaction"));
        else if (!entry->signIn || !signInAvailable(*entry))
            reply({}, std::string("interaction_unavailable"));
        else
            entry->signIn->request(params, incoming, std::move(reply));
        return;
    }
    if (method == std::string("library.read")) {
        requestLibraryRead(*entry, generation, params, incoming, std::move(reply));
        return;
    }
    if (method == std::string("library.command")) {
        requestLibraryCommand(*entry, generation, params, incoming, std::move(reply));
        return;
    }
    if (method != std::string("connections.open")) { reply({}, std::string("unknown_method")); return; }
    const auto rejectOpen = [&](const std::string &code) {
        if (!entry->binding && !entry->opening) {
            failPendingScoped(*entry, code, std::string("Extension connection could not be opened"));
            failPendingTrackThumbs(id);
        }
        reply({}, code);
    };
    if (!containsStr(entry->manifest.status.granted, "connections")) {
        rejectOpen(std::string("capability_denied")); return;
    }
    if (!initialized || !backlogsLoaded) { rejectOpen(std::string("storage_unavailable")); return; }
    if (entry->opening || entry->removing || entry->updating) { rejectOpen(std::string("connection_busy")); return; }
    const auto account = muzaiten::native::getString(params, "account");
    const auto name = muzaiten::native::getString(params, "name");
    if (account.empty() || account == ExtensionCatalogue::extensionOwnerAccountToken
        || muzaiten::native::countUtf8CodePoints(account) > 512 || account.find('\0') != std::string::npos
        || name.empty() || muzaiten::native::countUtf8CodePoints(name) > 80 || name.find('\0') != std::string::npos) {
        rejectOpen(std::string("invalid_connection")); return;
    }
    if ((params.contains("connection") || params.contains("generation"))
        && (!entry->binding || ExtensionConnectionRef::read(params) != entry->binding)) {
        rejectOpen(std::string("stale_connection")); return;
    }
    entry->opening = incoming;
    clearLibraryCursors(*entry);
    invalidateCatalogue(*entry, std::string("stale_connection"));
    invalidateSecretBinding(*entry);
    invalidateSignIn(*entry);
    q->extensionsChanged();
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::Open;
    operation.extension = id;
    operation.fingerprint = entry->manifest.fingerprint;
    operation.ref = entry->binding.value_or(ExtensionConnectionRef{});
    const auto acctDigest = muzaiten::native::sha256Bytes(account);
    operation.accountHash.assign(reinterpret_cast<const char *>(acctDigest.data()), acctDigest.size());
    operation.allowAfterRemoval = entry->allowAfterRemoval;
    if (entry->reopenOnly) operation.reopenOnly = entry->binding ? entry->binding : entry->reopenOnly;
    operation.stillRequested = [incoming] { return incoming->active(); };
    outbox.connections(std::move(operation), [this, id, generation, incoming, reply = std::move(reply)](auto rows, std::string code) {
        auto *updated = find(id);
        if (!updated) return;
        if (updated->opening == incoming) updated->opening.reset();
        const bool sameGen = updated->generation == generation;
        if (code.empty()) {
            const auto *previous = currentConnection(*updated);
            const bool replaced = previous && std::ranges::any_of(rows, [&](const auto &row) {
                return row.status.retired && row.status.ref.id == previous->status.ref.id;
            });
            updated->connections = std::move(rows);
            if (replaced) scheduleCredentialCleanup();
            const auto *row = currentConnection(*updated);
            const bool current = row && row->fingerprint == updated->manifest.fingerprint;
            if (current && live(*updated, generation) && updated->binding && updated->binding != row->status.ref)
                invalidateBinding(*updated);
            if (current && live(*updated, generation) && incoming->active()) {
                updated->allowAfterRemoval = false;
                if (!updated->errorConnection.empty() && updated->errorConnection != row->status.ref.id)
                    updated->accountErrors.clear();
                updated->binding = row->status.ref;
                updated->reportWakeAttempted = false;
                refreshServiceRouting(true);
                mediaResolver.notifySourceReadinessChanged(id, row->status.ref.id, true, {}, {});
                reply(row->status.ref.toJson(), {});
                flushPendingScoped(*updated);
                deliver(id);
                if (!pendingTrackThumbs.empty()) {
                    post([this] { pumpPendingTrackThumbnails(); });
                }
            } else if (sameGen && !updated->binding) {
                const std::string failCode = !incoming->active()
                    ? (incoming->remainingMs() <= 0 ? std::string("timeout") : std::string("canceled"))
                    : std::string("stale_connection");
                failPendingScoped(*updated, failCode, std::string("Extension connection could not be opened"));
                failPendingTrackThumbs(id);
            }
            q->extensionsChanged();
        } else {
            if (live(*updated, generation) && updated->reopenOnly && code == std::string("stale_connection")) {
                updated->reopenRejected = true;
                q->extensionsChanged();
            }
            if (sameGen) {
                failPendingScoped(*updated, code, std::string("Extension connection could not be opened"));
                failPendingTrackThumbs(id);
            }
            reply({}, code);
            if (code == std::string("storage_unavailable"))
                storageFailure(std::string("Extension connection could not be saved"));
        }
        scheduleWakes();
    });
}

void ExtensionHost::Impl::notified(const std::string &id, std::uint64_t generation, const std::string &name, const Json &data)
{
    auto *entry = find(id);
    if (!entry || !live(*entry, generation) || shuttingDown || !data.is_object()) return;
    auto &status = entry->manifest.status;
    const auto ref = ExtensionConnectionRef::read(data);
    const bool scoped = data.contains("connection") || data.contains("generation");
    if (scoped && (!ref || ref != entry->binding || entry->removing)) return;
    if (name == std::string("status")) {
        if (entry->binding && !entry->removing) {
            if (data.contains("account_label"))
                entry->accountLabel = truncateCodePoints(plainText(muzaiten::native::getString(data, "account_label")), 120);
            if (data.contains("account_handle"))
                entry->accountHandle = truncateCodePoints(plainText(muzaiten::native::getString(data, "account_handle")), 120);
        }
        if (const Json *avatarVal = muzaiten::native::findField(data, "account_avatar")) {
            const auto nextAvatar = entry->binding
                ? ExtensionArtworkDescriptor::parse(*avatarVal)
                : std::nullopt;
            if (entry->accountAvatar != nextAvatar) {
                entry->accountAvatar = nextAvatar;
                retireUnauthorizedAccountAvatars(*entry);
            }
        }
        const auto stateName = muzaiten::native::getString(data, "state");
        if (!data.contains("capability")) {
            if (scoped) return;
            const bool ready = stateName == std::string("ready");
            status.state = ready ? ExtensionStatus::State::Ready : ExtensionStatus::State::NeedsAttention;
            status.message = ready ? std::string() : std::string("Extension needs attention");
        } else {
            const auto cap = muzaiten::native::getString(data, "capability");
            const auto state = ExtensionReadiness::parseState(stateName);
            if (!state || !containsStr(status.granted, cap)) return;
            if (*state == ExtensionReadiness::State::NeedsSignIn) {
                if (entry->accountAvatar.has_value() || !entry->listedAccountAvatars.empty()) {
                    entry->accountAvatar.reset();
                    entry->listedAccountAvatars.clear();
                    retireUnauthorizedAccountAvatars(*entry);
                }
            }
            auto reason = muzaiten::native::getString(data, "reason");
            if (reason != std::string("storage_unavailable")
                && reason != std::string("upstream_unavailable")
                && ExtensionProcess::publicReason(reason).empty()) {
                reason.clear();
            }
            const ExtensionReadiness value{cap, *state, ref, reason};
            for (auto &known : status.readiness) {
                if (known.capability == cap && known.connection == ref) {
                    known = value;
                    serviceReadinessChanged(*entry, cap);
                    if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                        entry->signIn->end(ExtensionSignIn::State::Unavailable);
                    q->extensionsChanged();
                    return;
                }
            }
            status.readiness.push_back(value);
            serviceReadinessChanged(*entry, cap);
            if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                entry->signIn->end(ExtensionSignIn::State::Unavailable);
        }
        q->extensionsChanged();
        return;
    }
    if (name == std::string("lease.invalidated")) {
        if (!containsStr(status.granted, "lease")) return;
        if (containsStr(status.granted, "connections") && (!scoped || !ref || ref != entry->binding))
            return;
        const std::string leaseId = muzaiten::native::getString(data, "lease");
        const std::string reason = normalizeLeaseInvalidationReason(muzaiten::native::getString(data, "reason"));
        invalidateLeases(*entry, leaseId, reason, ref ? ref->id : std::string{});
        return;
    }
    if (!ref || !containsStr(status.granted, "work.status")) return;
    ExtensionWorkStatus work;
    int pending = 0, unknown = 0;
    if (!workCount(muzaiten::native::findField(data, "active"), work.active)
        || !workCount(muzaiten::native::findField(data, "pending"), pending)) return;
    work.pending = pending;
    if (const Json *unknownVal = muzaiten::native::findField(data, "unknown")) {
        if (!workCount(unknownVal, unknown) || unknown > pending) return;
        work.unknown = unknown;
    }
    if (const Json *wake = muzaiten::native::findField(data, "next_wake_ms");
        wake && !wake->is_null() && !extensionPositiveInteger(*wake, work.nextWakeMs)) return;
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::Work;
    operation.extension = id;
    operation.fingerprint = entry->manifest.fingerprint;
    operation.ref = *ref;
    operation.work = work;
    // Coalesce identical durable state while it is current. Active work is process-local.
    const auto *row = currentConnection(*entry);
    if (row && row->status.work.pending == work.pending && row->status.work.unknown == work.unknown
        && row->status.work.nextWakeMs == work.nextWakeMs && !entry->waking && entry->workWrites == 0) {
        updateActive(*entry, work.active);
        q->extensionsChanged();
        return;
    }
    if (entry->workWrites >= 16) {
        entry->process->stop();
        return;
    }
    ++entry->workWrites;
    outbox.connections(std::move(operation), [this, id, generation, ref, work](auto rows, std::string code) {
        auto *updated = find(id);
        if (!updated) return;
        --updated->workWrites;
        if (!code.empty()) {
            if (code == std::string("storage_unavailable"))
                storageFailure(std::string("Extension work status could not be saved"));
            return;
        }
        updated->connections = std::move(rows);
        updated->wakeFailed = false;
        if (live(*updated, generation) && updated->binding == ref) updateActive(*updated, work.active);
        q->extensionsChanged();
        scheduleWakes();
    });
}

void ExtensionHost::Impl::updateActive(Entry &entry, int active)
{
    // A continuous positive count cannot keep an otherwise idle helper alive indefinitely.
    if (!entry.activeHoldStarted && active > 0) {
        entry.activeHoldStarted = true;
        entry.activeUntil = muzaiten::native::Deadline(timing.activeWorkMs);
    }
    entry.activeWork = active;
}

bool ExtensionHost::Impl::removeConnection(Entry &entry, const ExtensionConnectionRef &ref)
{
    const auto *row = currentConnection(entry);
    if (!row || row->status.ref != ref || entry.opening || entry.updating || entry.checkingLaunch || entry.removing || !initialized || shuttingDown) return false;
    entry.removing = true;
    entry.helloRetries = 0;
    failPendingScoped(entry, std::string("stale_connection"), std::string("Extension connection was removed"));
    failPendingTrackThumbs(entry.manifest.status.id);
    invalidateCatalogue(entry, std::string("stale_connection"));
    invalidateSecretBinding(entry);
    invalidateSignIn(entry);
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::Remove;
    const auto id = operation.extension = row->extension;
    operation.fingerprint = row->fingerprint;
    operation.ref = ref;
    outbox.connections(std::move(operation), [this, id, ref](auto rows, std::string code) {
        auto *updated = find(id);
        if (!updated) return;
        updated->removing = false;
        if (!code.empty()) {
            storageFailure(std::string("Extension connection could not be removed"));
            scheduleWakes();
            return;
        }
        updated->connections = std::move(rows);
        updated->allowAfterRemoval = false;
        scheduleCredentialCleanup();
        if (updated->binding == ref) invalidateBinding(*updated, std::string("connection_removed"));
        q->extensionsChanged();
        scheduleWakes();
    });
    scheduleWakes();
    return true;
}

std::int64_t ExtensionHost::Impl::wakeAt(const Entry &entry) const
{
    const auto *row = currentConnection(entry);
    using State = ExtensionStatus::State;
    const auto &status = entry.manifest.status;
    if (!backlogsLoaded || shuttingDown || !entry.enabled || entry.blocked || entry.waking || entry.wakeFailed
        || entry.removing || entry.opening || (entry.process && entry.process->running() && !entry.process->ready())
        || status.state == State::Starting || status.state == State::NeedsApproval
        || status.state == State::Refused || !containsStr(status.granted, "work.status")
        || !containsStr(status.granted, "connections") || !row
        || row->fingerprint != entry.manifest.fingerprint || row->status.work.nextWakeMs == 0) return 0;
    if (entry.process && entry.process->ready() && entry.binding != row->status.ref) return 0;
    // The wake is a time of day, the retry delay a span.
    const std::int64_t delay = std::max<std::int64_t>(0, entry.retryAt - monotonicNow());
    return delay ? std::max(row->status.work.nextWakeMs, wakeNow() + delay) : row->status.work.nextWakeMs;
}

void ExtensionHost::Impl::scheduleWakes()
{
    std::int64_t earliest = 0;
    for (const auto &[id, entry] : entries) {
        const std::int64_t when = wakeAt(entry);
        if (when && (!earliest || when < earliest)) earliest = when;
    }
    if (!earliest) { wakeTimer.stop(); return; }
    wakeTimer.start(static_cast<int>(std::clamp<std::int64_t>(earliest - wakeNow(), 0, std::numeric_limits<int>::max())));
}

void ExtensionHost::Impl::serviceWakes()
{
    for (auto &[id, entry] : entries) {
        const std::int64_t when = wakeAt(entry);
        if (!when || when > wakeNow() || !start(entry)) continue;
        if (entry.process->ready()) consumeWake(entry);
    }
    scheduleWakes();
}

void ExtensionHost::Impl::consumeWake(Entry &entry)
{
    const std::int64_t when = wakeAt(entry);
    if (!when || when > wakeNow() || !eligible(entry)) return;
    const auto &row = *currentConnection(entry);
    entry.waking = true;
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::ConsumeWake;
    const auto id = operation.extension = row.extension;
    operation.fingerprint = row.fingerprint;
    operation.ref = row.status.ref;
    operation.work.nextWakeMs = row.status.work.nextWakeMs;
    outbox.connections(std::move(operation), [this, id](auto rows, std::string code) {
        auto *updated = find(id);
        if (!updated) return;
        updated->waking = false;
        if (code.empty()) {
            updated->connections = std::move(rows);
            q->extensionsChanged();
        } else if (code == std::string("storage_unavailable")) {
            updated->wakeFailed = true;
            storageFailure(std::string("Extension wake could not be saved"));
        }
        scheduleWakes();
    });
}

void ExtensionHost::Impl::storageFailure(const std::string &problem)
{
    // A store that accepts the check and still fails real work is asked less
    // and less often, and repeats no notice.
    const std::int64_t nowMs = monotonicNow();
    const bool relapsed = storageRecoveredMs && nowMs - *storageRecoveredMs < 60000;
    if (std::exchange(storageHealthy, false)) {
        storageCheckFailures = relapsed ? storageCheckFailures + 1 : 1;
        nextStorageCheckMs = nowMs + storageRetryDelayMs(storageCheckFailures);
    }
    storageError = error = problem;
    for (auto &[id, entry] : entries) entry.manifest.status.lastError = problem;
    if (!relapsed || problem != storageNotice) q->notice(problem, 12000);
    storageNotice = problem;
    q->extensionsChanged();
    syncMaintenanceTimer();
}

void ExtensionHost::Impl::refresh()
{
    if (!initialized || checkingFingerprints || refreshPending || shuttingDown) return;
    refreshPending = true;
    outbox.backlogs([this](std::vector<ExtensionBacklog> values, std::string problem) {
        refreshPending = false;
        if (!problem.empty()) {
            if (connectionStorage == ServiceRoutingTable::ConnectionStorage::Loading)
                connectionStorage = ServiceRoutingTable::ConnectionStorage::Unavailable;
            storageFailure(problem);
            return;
        }
        for (auto &[id, entry] : entries) {
            entry.manifest.status.outboxBacklog = 0;
            entry.manifest.status.oldestUnackedMs = 0;
            entry.reports.clear();
        }
        for (const auto &value : values) {
            if (!find(value.extension)) q->notice(std::string("Reports are retained for an uninstalled extension"), 12000);
            auto &entry = getOrRecordMissing(value.extension);
            entry.manifest.status.outboxBacklog = value.count;
            entry.manifest.status.oldestUnackedMs = value.oldestMs;
            entry.reports = value.groups;
        }
        for (auto &[id, entry] : entries) {
            if (std::ranges::none_of(entry.reports, &ExtensionReportGroup::visible))
                entry.backlogNotice = false;
        }
        const bool firstLoad = !std::exchange(backlogsLoaded, true);
        if (firstLoad) resumeReleaseApprovals();
        connectionStorage = ServiceRoutingTable::ConnectionStorage::Loaded;
        q->extensionsChanged();
        if (!shuttingDown) { tick(); scheduleWakes(); }
    });
}

bool ExtensionHost::Impl::recordIncompatibility(Entry &entry, const ExtensionManifest &current)
{
    if (current.status.state != ExtensionStatus::State::NeedsUpdate
        || current.status.id != entry.manifest.status.id
        || entry.manifest.status.message == std::string("Duplicate extension identifier")) return false;
    const auto &previous = entry.manifest.status;
    if (previous.state == current.status.state && previous.lastError == current.status.lastError
        && previous.missingRequirements == current.status.missingRequirements) return true;
    entry.enabled = false;
    replaceProcess(entry, current.status.compatibilityMessage());
    clearCheckedProvenance(entry);
    clearBinding(entry, std::string("extension_disabled"));
    auto next = current;
    next.status.outboxBacklog = entry.manifest.status.outboxBacklog;
    next.status.oldestUnackedMs = entry.manifest.status.oldestUnackedMs;
    entry.manifest = std::move(next);
    q->extensionsChanged();
    return true;
}

bool ExtensionHost::Impl::eligible(const Entry &entry)
{
    return !entry.updating && entry.enabled && entry.manifest.valid && !entry.blocked && !shuttingDown
        && entry.manifest.status.state != ExtensionStatus::State::NeedsApproval
        && entry.manifest.status.state != ExtensionStatus::State::Refused
        && entry.retryAt <= monotonicNow();
}

bool ExtensionHost::Impl::dispatchArtworkClear(Entry &entry)
{
    if (shuttingDown || !entry.enabled || entry.blocked || entry.removing || entry.idleStopping
        || !entry.process || !entry.process->ready()
        || !containsStr(entry.manifest.status.granted, ExtensionArtwork::capability))
        return false;
    const std::string key = artworkClearKey(entry.manifest.status.id);
    const std::string token = settings.setting(key);
    if (token.empty()) return false;
    entry.process->request(++nextRequest, std::string("resource.clear_cache"), Json::object(), ExtensionArtwork::deadlineMs,
        [this, key, token](Async::Result<Json> reply) {
            // A late receipt may only retire its own request. Unsupported helpers
            // have no blob-clear contract. Transient failures retry on next launch.
            if ((reply.error.code == "unknown_method"
                 || (reply.ok() && reply.value && muzaiten::native::getBool(*reply.value, "cleared", false)))
                && settings.setting(key) == token)
                settings.removeSetting(key);
        });
    return true;
}

bool ExtensionHost::Impl::start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly)
{
    if (!eligible(entry)) return false;
    if (entry.process && entry.process->running()) return true;
    const auto reread = ExtensionManifestReader::read(entry.manifest.path, paths.dataRoot);
    if (recordIncompatibility(entry, reread)) return false;
    const auto release = releaseRecordFor(releases, entry.manifest.status.id);
    const bool managedFilesValid = release.empty()
        || entry.manifest.path != releases.manifest(entry.manifest.status.id, release)
        || releases.verifyManagedFiles(entry.manifest.status.id, release);
    if (!managedFilesValid || !reread.valid || reread.fingerprint != entry.manifest.fingerprint
        || readApproval(settings.setting(approvalKey(entry.manifest.status.id))).fingerprint != reread.fingerprint) {
        entry.helloRetries = 0;
        failPendingScoped(entry, std::string("extension_unavailable"),
                          std::string("Extension requires approval before starting"));
        failPendingTrackThumbs(entry.manifest.status.id);
        entry.manifest.status.granted.clear();
        entry.manifest.status.state = ExtensionStatus::State::NeedsApproval;
        entry.manifest.status.message = !managedFilesValid
            ? std::string("Managed files changed. Install a verified release again.")
            : std::string("Manifest or executable changed; explicit approval is required");
        if (entry.manifest.status.outboxBacklog > 0)
            q->notice(std::string("Extension changed or was removed; pending reports are retained"), 12000);
        q->extensionsChanged();
        return false;
    }
    if (entry.process) {
        auto dead = std::move(entry.process);
        loop->post([dead = std::move(dead)]() mutable { dead.reset(); });
    }
    entry.reopenOnly = std::move(reopenOnly);
    entry.reopenRejected = false;
    const std::string id = entry.manifest.status.id;
    clearBinding(entry);
    entry.activeHoldStarted = false;
    entry.activeUntil = {};
    entry.manifest.status.readiness.clear();
    resetDelivery(entry);
    entry.retiredDelivery.clear();
    const auto generation = ++entry.generation;
    const Json effectiveSettings = effectiveSettingsFor(entry);
    auto process = std::make_shared<ExtensionProcess>(entry.manifest,
        joinFsPath(paths.dataRoot, id), joinFsPath(paths.stateRoot, id), joinFsPath(paths.cacheRoot, id),
        entry.diagnostics, effectiveSettings, loop);
    entry.process = process;
    entry.deliveredSettings = entry.manifest.status.settings.empty()
        ? std::nullopt : std::optional<Json>(effectiveSettings);
    process->speculativeLeaseCount = [this, id, generation]() -> std::size_t {
        const auto *current = find(id);
        if (!current || current->generation != generation) return 0;
        return static_cast<std::size_t>(std::ranges::count_if(
            current->leases, [](const auto &kv) { return kv.second.speculative; }));
    };
    entry.manifest.status.state = ExtensionStatus::State::Starting;
    syncMaintenanceTimer();
    process->releaseAbandonedLease = [this, id, generation](const std::string &leaseId, const std::string &occurrence,
                                                            const std::optional<ExtensionConnectionRef> &scope, bool speculative) {
        MediaLease lease;
        lease.speculative = speculative;
        lease.extensionId = id;
        lease.leaseId = leaseId;
        lease.occurrenceId = occurrence;
        lease.processGeneration = generation;
        if (scope) {
            lease.connectionId = scope->id;
            lease.connectionGeneration = scope->generation;
        }
        releaseLease(lease);
    };
    process->accountReply = [this, id, generation](const std::string &method,
            const std::optional<ExtensionConnectionRef> &scope, const std::string &code) {
        auto *current = find(id);
        if (!current || !live(*current, generation) || current->removing || current->opening
            || (scope && scope != current->binding)) return;
        if (code.empty()) {
            if (!current->accountErrors.erase(method)) return;
        } else {
            if (mapValue(current->accountErrors, method) == code) return;
            current->accountErrors.insert_or_assign(method, code);
            current->errorConnection = scope ? scope->id : std::string{};
        }
        refreshServiceRouting(true);
        q->extensionsChanged();
    };
    process->becameReady = [this, id, generation] {
        auto *current = find(id);
        if (!current || current->generation != generation) return;
        if (current->checkingLaunch) finishLaunch(id);
        current->helloRetries = 0;
        current->manifest.status.state = ExtensionStatus::State::Ready;
        current->manifest.status.message.clear();
        current->idleSince = now();
        dispatchArtworkClear(*current);
        mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
        q->extensionsChanged();
        scheduleWakes();
        deliver(id);
    };
    process->stopped = [this, id, generation](std::string reason, bool crashed) {
        auto *current = find(id);
        if (!current || current->generation != generation) return;
        if (current->checkingLaunch && !shuttingDown) {
            std::string code = std::string("handshake_failed");
            if (reason == "extension_failed_to_start") code = std::string("launch_failed");
            if (reason == "extension_hello_timeout") code = std::string("handshake_timeout");
            post([this, id, generation, code] {
                auto *failed = find(id);
                if (failed && failed->checkingLaunch && failed->generation == generation) rollbackRelease(id, code);
            });
        }
        current->fetching = false;
        current->idleStopping = false;
        current->opening.reset();
        current->deliveredSettings.reset();
        invalidateCatalogue(*current, reason == std::string("extension_protocol_error")
            ? std::string("invalid_catalogue_reply") : std::string("extension_unavailable"), false);
        failPendingScoped(*current, std::string("extension_unavailable"),
                          std::string("Extension stopped before its connection opened"));
        failPendingTrackThumbs(id);
        current->artworkRoot.reset();
        clearBinding(*current, std::string("extension_exited"));
        current->allowAfterRemoval = false;
        current->manifest.status.readiness.clear();
        current->delivered.clear();
        const auto retries = std::exchange(current->helloRetries, 0);
        if (crashed && !shuttingDown && current->enabled) {
            auto &crashes = current->crashes;
            const std::int64_t crashedAt = monotonicNow();
            std::erase_if(crashes, [crashedAt](std::int64_t t) { return crashedAt - t > 120000; });
            crashes.push_back(crashedAt);
            // A suspended host can outlive the rolling crash window during one startup.
            const bool missedHello = reason == "extension_hello_timeout" && !current->checkingLaunch
                && !current->removing && !current->updating;
            const auto failures = missedHello ? std::max(crashes.size(), retries + 1) : crashes.size();
            current->blocked = current->blocked || failures >= 3;
            constexpr std::int64_t delays[] = {1000, 5000, 30000};
            current->retryAt = crashedAt + delays[std::min<std::size_t>(failures - 1, 2)];
            current->manifest.status.state = current->blocked ? ExtensionStatus::State::Crashed : ExtensionStatus::State::Stopped;
            current->manifest.status.lastError = reason;
            if (current->blocked) {
                current->manifest.status.message = "Repeated failures; re-enable to retry";
                q->notice(std::string("An extension stopped after repeated failures"), 12000);
            } else if (missedHello) {
                current->helloRetries = failures;
                current->manifest.status.message = "Extension startup timed out";
                syncMaintenanceTimer();
            } else {
                current->manifest.status.message = "Extension stopped; retry is delayed";
            }
        } else if (!current->blocked) current->manifest.status.state = current->enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
        q->extensionsChanged();
        auto waiting = std::exchange(current->idleMediaRequests, {});
        for (auto &req : waiting) {
            if (requests.erase(req.id))
                request(id, std::string("media.resolve"), req.params,
                        std::move(req.done), req.timingAttempt, req.id);
        }
        scheduleWakes();
        if (shuttingDown) checkShutdown();
    };
    process->acknowledged = [this, id, generation](std::int64_t seq) { acknowledge(id, generation, seq); };
    process->notified = [this, id, generation](std::string name, Json data) {
        notified(id, generation, name, data);
    };
    process->requested = [this, id, generation](std::string method, Json params, auto incoming, auto reply) {
        requested(id, generation, method, params, incoming, std::move(reply));
    };
    q->extensionsChanged();
    if (entry.process != process || process->stopping() || shuttingDown) return false;
    if (!process->start()) {
        entry.deliveredSettings.reset();
        return false;
    }
    return true;
}

Async::RequestId ExtensionHost::Impl::requestTrackAction(const std::string &id, const std::string &method, Json params,
                                    const std::string &accountPin, std::function<void(Async::Result<Json>)> done,
                                    bool requireAccountPin)
{
    const auto connection = q->serviceRouting()->connectionForAccountPin(id, accountPin);
    if (!connection || (requireAccountPin && connection->empty())) {
        const auto requestId = ++nextRequest;
        post([requestId, done = std::move(done)]() mutable {
            done({requestId, 0, Async::Status::Failed, {},
                  {"needs_sign_in", "Sign in to the owning account to use this item."}});
        });
        return requestId;
    }
    if (!connection->empty()) params["connection"] = *connection;
    return request(id, method, params, std::move(done));
}

Async::RequestId ExtensionHost::Impl::request(const std::string &id, const std::string &method, const Json &params,
                         std::function<void(Async::Result<Json>)> done, std::uint64_t timingAttempt,
                         Async::RequestId deferredId)
{
    const auto requestId = deferredId ? deferredId : ++nextRequest;
    auto *entry = find(id);
    const bool media = method == std::string("media.resolve");
    const std::string purpose = muzaiten::native::getString(params, "purpose");
    const bool speculative = media && (purpose == std::string("prefetch")
        || purpose == std::string("prepare-next"));
    const bool foregroundMedia = media && !speculative;
    if (media && entry && entry->idleStopping && eligible(*entry)) {
        // The next resolve belongs to the replacement process generation.
        requests.insert_or_assign(requestId, id);
        if (foregroundMedia) beginForegroundMediaResolve(*entry, requestId);
        entry->idleMediaRequests.push_back({requestId, params, std::move(done), timingAttempt});
        return requestId;
    }
    const std::string capability = method == std::string("actions.invoke")
        ? std::string("actions")
        : (method == std::string("lease.check") || method == std::string("lease.release"))
            ? std::string("lease")
            : (method == std::string("playlists.list") || method == std::string("playlists.read")
               || method == std::string("playlists.apply_diff") || method == std::string("track.feedback"))
                ? std::string("playlists.write")
                : (method == std::string("radio.start") || method == std::string("radio.next")
                   || method == std::string("radio.tune"))
                    ? std::string("radio")
                    : (method == std::string("accounts.list") || method == std::string("accounts.switch"))
                        ? std::string("connections")
                        : method;
    const bool usesConnections = entry && containsStr(entry->manifest.status.granted, "connections");
    const auto *storedConn = entry ? currentConnection(*entry) : nullptr;
    const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
    const bool connectionRequiredFeature = media
        || capability == std::string("playlists.write")
        || capability == std::string("radio")
        || method == std::string("accounts.list")
        || method == std::string("accounts.switch");
    const bool connectionScopedMethod = connectionRequiredFeature
        || method == std::string("actions.invoke");
    const auto expectedId = muzaiten::native::getString(params, "connection");
    const auto expectedBinding = entry && entry->binding ? entry->binding
        : hasStoredConn ? std::optional{storedConn->status.ref} : std::nullopt;
    const bool wrongAccount = !expectedId.empty() && (!usesConnections || !expectedBinding
        || expectedBinding->id != expectedId);
    const std::string account = expectedBinding ? expectedBinding->id : std::string{};
    if (entry && media && !wrongAccount) {
        if (const auto readiness = explicitCapabilityReadiness(*entry, std::string("media.resolve"));
            readiness && readiness->state != ExtensionReadiness::State::Ready) {
            if (deferredId && foregroundMedia) endForegroundMediaResolve(*entry, requestId);
            std::string code;
            std::string message;
            switch (readiness->state) {
            case ExtensionReadiness::State::NeedsSignIn:
                code = std::string("needs_sign_in");
                message = std::string("Sign-in required. Open Accounts and activity to connect or sign in.");
                break;
            case ExtensionReadiness::State::Degraded:
                code = readiness->reason.empty() ? std::string("degraded") : readiness->reason;
                message = "Extension playback is unavailable (" + code + ")";
                break;
            case ExtensionReadiness::State::Unavailable:
                code = readiness->reason == std::string("storage_unavailable")
                    ? readiness->reason : std::string("unavailable");
                message = code == std::string("storage_unavailable")
                    ? std::string("Extension report storage is unavailable")
                    : (!readiness->reason.empty()
                        ? ("Extension playback is unavailable (" + readiness->reason + ")")
                        : std::string("Extension playback is unavailable (unavailable)"));
                break;
            case ExtensionReadiness::State::Ready:
                break;
            }
            Async::Error err{code, message};
            err.reason = ExtensionProcess::publicReason(readiness->reason);
            post([requestId, err = std::move(err), done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {}, std::move(err)});
            });
            return requestId;
        }
        const std::string accountKey = expectedBinding
            ? expectedBinding->id + ':' + std::to_string(expectedBinding->generation) : std::string{};
        if (entry->speculativeAccount != accountKey) {
            entry->speculativeAccount = accountKey;
            entry->speculativeBlockedUntil = 0;
            entry->lastSpeculativeResolveAt = 0;
        }
        if (purpose == std::string("play")) {
            entry->speculativeBlockedUntil = 0;
            const std::vector<Async::RequestId> pending(entry->speculativeResolves.begin(), entry->speculativeResolves.end());
            for (const auto pendingId : pending) cancel(pendingId);
            const auto held = mapValues(entry->leases);
            for (const auto &lease : held) if (lease.speculative) releaseLease(lease);
        }
        if (speculative) {
            const auto &cap = entry->manifest.status.streamingCapacity;
            const int depth = purpose == std::string("prepare-next")
                ? 1 : muzaiten::native::getInt(params, "prefetch_depth", 0);
            const std::int64_t current = monotonicNow();
            const bool prefetchOff = purpose == ExtensionProtocol::prefetch
                && !containsStr(entry->manifest.negotiatedFeatures, ExtensionProtocol::prefetch);
            const bool paused = prefetchOff || entry->speculativeBlockedUntil == -1
                || entry->speculativeBlockedUntil > current;
            const std::size_t pendingForAccount = static_cast<std::size_t>(std::ranges::count_if(
                entry->pendingLeaseResolves, [&](const auto &kv) { return kv.second == account; }));
            const bool full = depth < 0 || depth > cap.maxPrefetchDepth
                || !entry->speculativeResolves.empty()
                || entry->leases.size() + pendingForAccount >= static_cast<std::size_t>(cap.peakLiveLeases)
                || entry->readCount(account) >= static_cast<std::size_t>(cap.concurrentReads)
                || (entry->lastSpeculativeResolveAt > 0
                    && current - entry->lastSpeculativeResolveAt < cap.minSpeculativeResolveIntervalMs);
            if (paused || full) {
                const std::string code = paused ? "prefetch_declined" : "capacity_exhausted";
                post([requestId, code, done = std::move(done)]() mutable {
                    done({requestId, 0, Async::Status::Failed, {}, {code, "Speculative stream is unavailable"}});
                });
                return requestId;
            }
        }
    }
    const bool reopenRejectedLive = entry && entry->reopenRejected && entry->process && entry->process->running();
    const bool deferForConnection = connectionScopedMethod
        && usesConnections && entry && !entry->binding && hasStoredConn && !entry->removing;
    if (wrongAccount || !entry || !containsStr(entry->manifest.status.granted, capability)
        || (entry->binding && (entry->opening || entry->removing))
        || (usesConnections && entry->removing && (connectionScopedMethod || hasStoredConn))
        || (deferForConnection && reopenRejectedLive)
        || (connectionRequiredFeature && usesConnections && !entry->binding && !hasStoredConn)
        || !start(*entry, deferForConnection ? expectedBinding : std::nullopt)) {
        const std::string code = (wrongAccount || (deferForConnection && reopenRejectedLive))
            ? "stale_connection"
            : (connectionRequiredFeature && usesConnections && entry && !entry->binding && !hasStoredConn)
            ? "needs_sign_in"
            : (foregroundMedia && entry && entry->blocked && entry->enabled
               && entry->manifest.status.lastError == "extension_hello_timeout")
            ? "extension_hello_timeout" : "extension_unavailable";
        if (deferredId && entry && foregroundMedia) endForegroundMediaResolve(*entry, requestId);
        post([requestId, code, done = std::move(done)]() mutable {
            done({requestId, 0, Async::Status::Failed, {}, {code, "Extension is unavailable or needs approval"}});
        });
        return requestId;
    }
    requests.insert_or_assign(requestId, id);
    if (speculative) {
        entry->speculativeResolves.insert(requestId);
        entry->lastSpeculativeResolveAt = monotonicNow();
    }
    if (media) {
        if (containsStr(entry->manifest.status.granted, "lease"))
            entry->pendingLeaseResolves.insert_or_assign(requestId, account);
        entry->mediaResolves.insert(requestId);
        if (foregroundMedia) beginForegroundMediaResolve(*entry, requestId);
        auto original = std::move(done);
        done = [this, id, requestId, speculative, account = entry->speculativeAccount,
                callback = std::move(original)](Async::Result<Json> result) mutable {
            if (auto *current = find(id)) {
                current->mediaResolves.erase(requestId);
                scheduleAutoUpdate();
                current->pendingLeaseResolves.erase(requestId);
                current->speculativeResolves.erase(requestId);
                if (!speculative) endForegroundMediaResolve(*current, requestId);
                if (speculative && current->speculativeAccount == account
                    && (result.error.code == "capacity_exhausted"
                        || result.error.code == "prefetch_declined")) {
                    current->speculativeBlockedUntil = result.error.retryAfterMs
                        ? monotonicNow() + *result.error.retryAfterMs : -1;
                }
            }
            callback(std::move(result));
        };
    }
    entry->idleSince = now();
    if (entry->activeWork == 0) entry->activeHoldStarted = false;
    const int requestDeadlineMs =
        (method == std::string("actions.invoke")
         || method == std::string("playlists.read")
         || method == std::string("playlists.apply_diff"))
            ? 30000
            : (method == std::string("accounts.list") || method == std::string("accounts.switch"))
                ? 15000 : 8000;
    if (deferForConnection) {
        entry->pendingScoped.push_back({requestId, entry->generation, method, *expectedBinding, params,
                                     std::move(done), monotonicNow() + requestDeadlineMs, timingAttempt});
        syncMaintenanceTimer();
        return requestId;
    }
    Json scoped = params.is_object() ? params : Json::object();
    if (entry->binding) {
        const auto context = entry->binding->toJson();
        for (auto it = context.begin(); it != context.end(); ++it) scoped[it.key()] = it.value();
    }
    entry->process->request(requestId, method, scoped, requestDeadlineMs, [this, requestId, foregroundMedia, done = std::move(done)](auto result) mutable {
        requests.erase(requestId);
        // The process fails unsent requests before stopped publishes the playback wait reason.
        if (foregroundMedia && result.error.code == "extension_hello_timeout") {
            post([done = std::move(done), result = std::move(result)]() mutable { done(std::move(result)); });
            return;
        }
        done(std::move(result));
    }, timingAttempt);
    return requestId;
}

void ExtensionHost::Impl::cancel(Async::RequestId requestId)
{
    if (artwork.contains(requestId)) {
        abandonArtwork(requestId, std::string("canceled"));
        return;
    }
    for (auto it = catalogue.begin(); it != catalogue.end(); ++it) {
        if (!it->second.pending || it->second.pending->id != requestId) continue;
        abandonCatalogue(it->first, std::string("canceled"));
        return;
    }
    auto *entry = find(mapValue(requests, requestId));
    if (entry) {
        for (auto it = entry->idleMediaRequests.begin(); it != entry->idleMediaRequests.end(); ++it) {
            if (it->id != requestId) continue;
            auto done = std::move(it->done);
            entry->idleMediaRequests.erase(it);
            requests.erase(requestId);
            endForegroundMediaResolve(*entry, requestId);
            post([requestId, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Canceled, {},
                      {"canceled", "Extension request canceled"}});
            });
            return;
        }
        for (std::size_t i = 0; i < entry->pendingScoped.size(); ++i) {
            if (entry->pendingScoped[i].id != requestId) continue;
            auto canceled = std::move(entry->pendingScoped[i]);
            entry->pendingScoped.erase(entry->pendingScoped.begin() + static_cast<std::ptrdiff_t>(i));
            requests.erase(requestId);
            endForegroundMediaResolve(*entry, requestId);
            post([requestId, done = std::move(canceled.done)]() mutable {
                if (done) done({requestId, 0, Async::Status::Canceled, {},
                                {"canceled", "Extension request canceled"}});
            });
            return;
        }
        if (entry->process) entry->process->cancel(requestId);
    }
}

std::string ExtensionHost::Impl::reportReason(const Entry &entry, const ExtensionReportGroup &group)
{
    const auto &grants = entry.manifest.status.granted;
    const auto *row = currentConnection(entry);
    if (!group.connection.empty() && (!row || row->status.ref.id != group.connection))
        return std::string("retired");
    const bool scoped = containsStr(grants, "connections");
    if (group.connection.empty() && (entry.connections.size() > 1 || (!row && scoped)
        || (!scoped && !entry.connections.empty()))) return std::string("unbound");
    if (!entry.enabled || entry.blocked || entry.updating || !containsStr(grants, "playback.report")
        || (!scoped && !group.connection.empty())) return std::string("unavailable");
    if (scoped && (entry.removing || entry.opening || !row || row->fingerprint != entry.manifest.fingerprint
        || entry.binding != row->status.ref)) return std::string("disconnected");
    return std::string("pending");
}

bool ExtensionHost::Impl::reportWork(const Entry &entry)
{
    return std::ranges::any_of(entry.reports, [&entry](const auto &group) {
        if (!group.count) return false;
        const auto reason = reportReason(entry, group);
        if (reason == "pending") return true;
        // A saved binding gets one scoped wake. A refused or absent handshake
        // leaves it disconnected until a connection is explicitly established.
        const auto *row = currentConnection(entry);
        return reason == "disconnected" && row && row->fingerprint == entry.manifest.fingerprint
            && !entry.reportWakeAttempted && !entry.binding && !entry.opening && !entry.removing
            && (!entry.process || !entry.process->running());
    });
}

bool ExtensionHost::Impl::canRetryReport(const Entry &entry, const ExtensionReportGroup &group)
{
    return reportReason(entry, group) == "pending" && !entry.idleStopping
        && (!group.connection.empty() || !containsStr(entry.manifest.status.granted, "connections"));
}

std::string ExtensionHost::Impl::reportTarget(const Entry &entry, const ExtensionReportGroup &group)
{
    const auto *row = currentConnection(entry);
    const Json scope = Json::array({
        entry.reportScope,
        group.extension,
        group.connection,
        std::to_string(group.lastSequence),
        group.count,
        group.visible,
        group.oldestMs,
        row ? row->status.ref.toJson() : Json::object(),
        static_cast<std::int64_t>(entry.connections.size()),
        std::to_string(entry.deliveryEpoch),
        reportReason(entry, group),
    });
    const std::string encoded = muzaiten::native::dumpJson(scope);
    return muzaiten::native::sha256Hex(encoded);
}

Json ExtensionHost::Impl::reportGroups(const Entry &entry)
{
    Json groups = Json::array();
    for (const auto &group : entry.reports) {
        groups.push_back(Json{
            {"target", reportTarget(entry, group)},
            {"count", group.count},
            {"visible", group.visible},
            {"oldest_ms", group.oldestMs},
            {"connection", group.connection},
            {"reason", reportReason(entry, group)},
            {"can_retry", canRetryReport(entry, group)},
        });
    }
    return groups;
}

void ExtensionHost::Impl::deliver(const std::string &id)
{
    auto *entry = find(id);
    if (!initialized || !storageHealthy || !entry || (!eligible(*entry) && !shutdownDraining)
        || !entry->enabled || !entry->process || !entry->process->ready()
        || entry->managingReports || entry->fetching || entry->ackWriting || entry->delivered.size() >= 256
        || !containsStr(entry->manifest.status.granted, "playback.report")) return;
    const bool usesConnections = containsStr(entry->manifest.status.granted, "connections");
    if (!usesConnections && !entry->connections.empty()) return;
    const auto *bound = currentConnection(*entry);
    if (usesConnections && (!entry->binding || entry->opening || entry->removing || !bound
        || bound->status.ref != *entry->binding || bound->fingerprint != entry->manifest.fingerprint)) return;
    entry->fetching = true;
    const auto generation = entry->generation;
    const auto epoch = entry->deliveryEpoch;
    const auto onEvents = [this, id, generation, epoch](std::vector<ExtensionOutboxEvent> events, std::string problem) {
        auto *current = find(id);
        if (!current || current->generation != generation || current->deliveryEpoch != epoch) return;
        current->fetching = false;
        if (!problem.empty()) { storageFailure(problem); return; }
        if ((!eligible(*current) && !shutdownDraining) || !current->enabled
            || !current->process || !current->process->ready() || current->opening || current->removing
            || current->managingReports) return;
        for (const auto &event : events) {
            if (current->delivered.contains(event.sequence)) {
                current->lastSent = event.sequence;
                continue;
            }
            if (!current->process->sendEvent(event.sequence, event.data)) break;
            current->delivered.insert_or_assign(event.sequence, event.connectionId);
            current->lastSent = event.sequence;
            current->idleSince = now();
            if (current->activeWork == 0) current->activeHoldStarted = false;
        }
        if (shutdownDraining) checkShutdown();
    };
    const int limit = 256 - static_cast<int>(entry->delivered.size());
    if (usesConnections) {
        outbox.pendingForConnection(id, entry->binding->id, entry->connections.size() <= 1,
                                    entry->lastSent, limit, onEvents);
    } else {
        outbox.pendingForConnection(id, {}, false, entry->lastSent, limit, onEvents);
    }
}

void ExtensionHost::Impl::acknowledge(const std::string &id, std::uint64_t generation, std::int64_t seq)
{
    auto *entry = find(id);
    if (!entry || entry->generation != generation) return;
    if (seq <= entry->lastAck && entry->acknowledgedDelivered.contains(seq)) return;
    if (!entry->delivered.contains(seq)) {
        if (entry->retiredDelivery.contains(seq)) return;
        entry->manifest.status.lastError = std::string("extension_invalid_ack");
        entry->blocked = true;
        entry->manifest.status.state = ExtensionStatus::State::Refused;
        entry->process->stop();
        q->notice(std::string("Extension acknowledged a report it was not delivered"), 12000);
        q->extensionsChanged();
        return;
    }
    entry->ackWanted = std::max(entry->ackWanted, seq);
    if (entry->ackWriting) return;
    writeAck(id, generation);
}

void ExtensionHost::Impl::writeAck(const std::string &id, std::uint64_t generation)
{
    auto *entry = find(id);
    if (!entry || entry->generation != generation || (shuttingDown && !shutdownDraining)) return;
    entry->ackWriting = true;
    const auto seq = entry->ackWanted;
    const auto epoch = entry->deliveryEpoch;
    std::vector<std::int64_t> batch;
    for (const auto &[delivered, _] : entry->delivered)
        if (delivered <= seq) batch.push_back(delivered);
    if (batch.empty()) {
        // A discard may have retired a queued acknowledgement during the preceding write.
        entry->ackWanted = entry->lastAck;
        entry->ackWriting = false;
        return;
    }
    outbox.acknowledge(id, std::move(batch), [this, id, generation, epoch, seq](bool ok, std::string problem) {
        auto *current = find(id);
        if (!ok) { storageFailure(problem); }
        else if (!shuttingDown) refresh();
        if (!current || current->generation != generation || current->deliveryEpoch != epoch) {
            if (shutdownDraining) checkShutdown();
            return;
        }
        current->ackWriting = false;
        if (!ok) {
            if (shutdownDraining) checkShutdown();
            return;
        }
        current->lastAck = seq;
        std::int64_t ackedCount = 0;
        for (auto it = current->delivered.begin(); it != current->delivered.end();) {
            if (it->first <= seq) {
                current->acknowledgedDelivered.insert(it->first);
                if (shutdownDraining)
                    for (auto &group : current->reports)
                        if (group.connection == it->second && group.count > 0) --group.count;
                it = current->delivered.erase(it);
                ++ackedCount;
            } else ++it;
        }
        if (shutdownDraining && ackedCount > 0) {
            current->manifest.status.outboxBacklog = std::max<std::int64_t>(0, current->manifest.status.outboxBacklog - ackedCount);
        }
        while (current->acknowledgedDelivered.size() > 256)
            current->acknowledgedDelivered.erase(std::min_element(current->acknowledgedDelivered.begin(), current->acknowledgedDelivered.end()));
        if (current->ackWanted > seq) writeAck(id, generation); else deliver(id);
        if (shutdownDraining) checkShutdown();
    });
}

bool ExtensionHost::Impl::needsMaintenance() const
{
    if (shuttingDown) return false;
    if (initialized && !storageHealthy && !outboxClosing && !outboxClosed) return true;
    for (const auto &[id, entry] : entries) {
        if (entry.helloRetries || !entry.pendingScoped.empty()) return true;
        if (!entry.pendingReportAppends.empty()) return true;
        if (reportWork(entry) || (entry.process && (entry.process->running()
            || entry.manifest.status.state == ExtensionStatus::State::Starting))) return true;
    }
    return false;
}

void ExtensionHost::Impl::syncMaintenanceTimer()
{
    if (needsMaintenance()) {
        if (!maintenance.isActive()) maintenance.start();
    } else if (maintenance.isActive()) {
        maintenance.stop();
    }
}

void ExtensionHost::Impl::tick()
{
    if (shuttingDown) {
        maintenance.stop();
        return;
    }
    for (auto &[id, entry] : entries) {
        const std::int64_t nowMs = now();
        const std::int64_t scopedNowMs = monotonicNow();
        for (std::size_t i = entry.pendingScoped.size(); i-- > 0;) {
            if (scopedNowMs < entry.pendingScoped[i].deadlineMs) continue;
            auto expired = std::move(entry.pendingScoped[i]);
            entry.pendingScoped.erase(entry.pendingScoped.begin() + static_cast<std::ptrdiff_t>(i));
            requests.erase(expired.id);
            post([reqId = expired.id, done = std::move(expired.done)]() mutable {
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {"timeout", "Extension connection did not open in time"}});
            });
        }
        if (!pendingTrackThumbs.empty()) {
            for (std::size_t i = pendingTrackThumbs.size(); i-- > 0;) {
                if (pendingTrackThumbs.at(i).extensionId != id) continue;
                if (pendingTrackThumbs.at(i).deadlineMs > 0 && nowMs >= pendingTrackThumbs.at(i).deadlineMs) {
                    PendingTrackThumb expired = std::move(pendingTrackThumbs[i]);
                    pendingTrackThumbs.erase(pendingTrackThumbs.begin() + static_cast<std::ptrdiff_t>(i));
                    failTrackThumbJob(expired, std::string("timeout"));
                }
            }
        }
        if (!entry.backlogNotice && std::ranges::any_of(entry.reports, [nowMs](const auto &group) {
            return group.oldestVisibleMs > 0 && nowMs - group.oldestVisibleMs > 24LL * 60 * 60 * 1000;
        })) {
            entry.backlogNotice = true;
            q->notice(std::string("An extension has reports pending for more than 24 hours"), 12000);
        }
        if (initialized && !outboxClosing && !outboxClosed
            && !entry.pendingReportAppends.empty() && !entry.reportAppendInFlight
            && scopedNowMs >= entry.nextReportAppendRetryMs) {
            dispatchNextReportAppend(id);
        }
        // A timeout reports failure before the process loop confirms exit.
        if (entry.helloRetries && entry.manifest.status.state == ExtensionStatus::State::Stopped
            && entry.process && !entry.process->running() && !entry.process->stopping() && eligible(entry))
            start(entry, entry.reopenOnly);
        const bool work = reportWork(entry);
        if (work && eligible(entry) && !entry.managingReports) {
            const auto *row = currentConnection(entry);
            if (row && !entry.binding) entry.reportWakeAttempted = true;
            if (start(entry, row ? std::optional(row->status.ref) : std::nullopt)) deliver(id);
        }
        if (entry.process && entry.process->ready() && entry.process->idle() && !work
            && !entry.opening && !entry.managingReports
            && entry.totalPendingWrites() == 0 && entry.delivered.empty() && entry.leases.empty()
            && entry.pendingScoped.empty() && !entry.libraryRead
            && (!entry.signIn || !entry.signIn->active())
            && std::ranges::none_of(catalogueRoutes, [&](const auto &kv) {
                return kv.second && kv.second->extension == id;
            })
            && std::ranges::none_of(artwork, [&](const auto &kv) { return kv.second.done && kv.second.session.extension == id; })
            && std::ranges::none_of(pendingTrackThumbs, [&](const auto &job) { return job.extensionId == id; })
            && (entry.activeWork == 0 || entry.activeUntil.hasExpired()) && nowMs - entry.idleSince >= timing.idleMs) {
            entry.idleStopping = true;
            entry.process->stop();
        }
    }
    checkStorage();
    syncMaintenanceTimer();
}

void ExtensionHost::Impl::finishShutdown(bool clean)
{
    shutdownTimer.stop();
    shutdownDraining = false;
    auto callbacks = std::move(shutdownDone);
    for (auto &done : callbacks) if (done) done(clean);
}

void ExtensionHost::Impl::beginShutdownStop()
{
    shutdownDraining = false;
    for (auto &[id, entry] : entries) {
        if (entry.disableStopTimer) {
            entry.disableStopTimer->stop();
            entry.disableStopTimer.reset();
        }
        entry.leases.clear();
        failPendingScoped(entry, std::string("extension_unavailable"), std::string("Extension host is shutting down"));
        failIdleMediaRequests(entry, std::string("extension_unavailable"), std::string("Extension host is shutting down"));
        failPendingTrackThumbs(id);
        entry.artworkRoot.reset();
        clearLibraryCursors(entry);
        if (entry.process) entry.process->stop();
    }
}

void ExtensionHost::Impl::checkShutdown()
{
    if (shutdownStarting || shutdownDone.empty()) return;
    if (shutdownDraining) {
        bool drainBusy = false;
        for (const auto &[id, entry] : entries) {
            if (entry.pendingWrites > 0 || entry.reportAppendInFlight
                || entry.hasDrainableReportAppends()
                || entry.ackWriting || entry.fetching) drainBusy = true;
            if (entry.process && entry.process->running()) {
                if (!entry.delivered.empty() || !entry.process->idle()) drainBusy = true;
                if (reportWork(entry)
                    && containsStr(entry.manifest.status.granted, "playback.report")
                    && (!containsStr(entry.manifest.status.granted, "connections") || entry.binding)) {
                    drainBusy = true;
                }
            }
        }
        if (!drainBusy || monotonicNow() >= shutdownDrainUntil) {
            beginShutdownStop();
        } else {
            return;
        }
    }
    const bool reportWritesDrained = std::ranges::none_of(entries, [](const auto &kv) {
        const auto &entry = kv.second;
        return entry.pendingWrites > 0 || entry.reportAppendInFlight || entry.hasDrainableReportAppends();
    });
    if (!outboxClosing && ((correlationsDrained && reportWritesDrained) || monotonicNow() >= shutdownDeadline)) {
        outboxClosing = true;
        outbox.shutdown([this] { outboxClosed = true; storageHealthy = false; checkShutdown(); });
    }
    bool running = false;
    for (auto &[id, entry] : entries) {
        if (entry.process && entry.process->running()) running = true;
    }
    if (!shutdownExpired && monotonicNow() >= shutdownDeadline) {
        shutdownExpired = true;
        q->notice(std::string("Extension shutdown exceeded its budget; retained reports will recover on restart"), 12000);
    }
    const bool hardTimeoutReached = shutdownExpired && outboxClosed && !running
        && monotonicNow() >= shutdownDeadline + 2000;
    if ((outboxClosed && !running && secrets.idle() && artwork.empty()
         && !libraryRead && approvalRunning == 0) || hardTimeoutReached) {
        finishShutdown(!shutdownExpired && correlationsDrained && shutdownStorageClean);
    }
}

ExtensionHost::Paths ExtensionHost::defaultPaths(const AppPaths::Profile &profile)
{
    Paths paths;
    const std::string root = profile.root;
    paths.profileRoot = root;
    paths.configRoot = profile.config;
    paths.dataRoot = joinFsPath(AppPaths::dataDir(profile, true), std::string("extensions-data"));
    paths.stateRoot = joinFsPath(AppPaths::stateDir(profile, true), std::string("extensions"));
    paths.cacheRoot = joinFsPath(AppPaths::cacheDir(profile, true), std::string("extensions"));
    paths.outboxPath = joinFsPath(AppPaths::stateDir(profile, true), std::string("extensions.sqlite"));
    paths.manifestDirs.push_back(root.empty()
        ? joinFsPath(AppPaths::dataDir(profile, true), std::string("extensions"))
        : joinFsPath(root, std::string("data/extensions")));
    if (root.empty()) {
        const char *xdg = std::getenv("XDG_DATA_DIRS");
        const std::string_view system = (xdg != nullptr && xdg[0] != '\0')
            ? std::string_view(xdg)
            : std::string_view("/usr/local/share:/usr/share");
        for (const auto dir : muzaiten::native::split(system, ':', false))
            paths.manifestDirs.push_back(joinFsPath(std::string(dir), std::string("muzaiten/extensions")));
    }
    if (const char *extra = std::getenv("MUZAITEN_EXTENSIONS_PATH"); extra != nullptr && extra[0] != '\0') {
        for (const auto dir : muzaiten::native::split(extra, ':', false))
            paths.manifestDirs.push_back(std::string(dir));
    }
    return paths;
}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, muzaiten::native::EventLoop *loop)
    : ExtensionHost(std::move(paths), settings, Timing{}, loop) {}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop)
    : ExtensionHost(std::move(paths), settings, std::move(timing), loop, ApprovalStart::Immediate) {}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, muzaiten::native::EventLoop *loop, ApprovalStart start)
    : d(std::make_unique<Impl>(this, std::move(paths), settings, std::move(timing), loop))
{
    if (start == ApprovalStart::Immediate) beginApprovalChecks();
}
muzaiten::native::AliveToken ExtensionHost::aliveToken() const noexcept
{
    return d ? d->alive.token() : muzaiten::native::AliveToken{};
}
void ExtensionHost::startReportStorage() { d->startReportStorage(); }
void ExtensionHost::beginApprovalChecks()
{
    d->startReportStorage();
    d->verifyApprovals();
    if (onlineReleaseChecks() && !d->releaseTimer.isActive()) d->releaseTimer.start(0);
}
ExtensionHost::~ExtensionHost()
{
    d->alive.invalidate();
    d->activationCheck.reset();
    for (const auto &[k, navigation] : d->catalogue) Impl::clearCatalogueOwnerHook(navigation.owner);
    for (const auto &[k, job] : d->artwork) {
        job.permit->canceled = true;
        if (job.timer) job.timer->stop();
    }
    for (auto &[id, entry] : d->entries) d->clearLibraryCursors(entry);
    d->secrets.stop();
    for (auto &[id, entry] : d->entries) {
        entry.disableStopTimer.reset();
        entry.signIn.reset();
        entry.process.reset();
    }
}
bool ExtensionHost::needsCompatibilityReleaseCheck(const std::string &id, bool remoteChecksEnabled) const
{
    const auto *entry = d->find(id);
    return remoteChecksEnabled && entry && entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate;
}

std::vector<ExtensionStatus> ExtensionHost::extensions() const
{
    return extensionStatuses({}, false);
}
std::vector<ExtensionStatus> ExtensionHost::extensionStatuses(const std::string &filter, bool inspectFiles) const
{
    std::vector<ExtensionStatus> statuses;
    const bool hasSignInSlot = d->signInSlotAvailable();
    for (const auto &[id, entry] : d->entries) {
        if (!filter.empty() && id != filter) continue;
        auto status = entry.manifest.status;
        const auto release = releaseRecordFor(d->releases, id);
        if (!release.empty() && entry.manifest.path == d->releases.manifest(id, release)) {
            status.releaseSource = std::string("managed");
            const auto trust = muzaiten::native::getString(release, "trust");
            if (trust == "first-party" || trust == "third-party") status.releaseTrust = trust;
            status.publisherFingerprint = muzaiten::native::getString(release, "fingerprint");
            status.autoUpdateEligible = !status.publisherFingerprint.empty() && !muzaiten::native::getString(release, "repository").empty()
                && (trust == "first-party" || trust == "third-party");
            status.autoUpdate = status.autoUpdateEligible && d->autoEnabled(id);
            status.autoUpdateReason = muzaiten::native::getString(release, "auto_reason");
            status.reviewDigest = muzaiten::native::getString(release, "review_digest");
            status.failedVersion = muzaiten::native::getString(release, "failed_version");
            status.rollbackReason = muzaiten::native::getString(release, "rollback_reason");
            const auto available = muzaiten::native::getObjectOrEmpty(release, "available");
            status.remoteVersion = muzaiten::native::getString(available, "version");
            status.releaseHold = muzaiten::native::getString(available, "hold");
        }
        if (entry.helloRetries && !d->shuttingDown) {
            status.message = status.state == ExtensionStatus::State::Starting
                ? "Retrying extension startup" : "Extension startup timed out, retrying shortly";
        } else if ((status.state == ExtensionStatus::State::Ready || status.state == ExtensionStatus::State::NeedsAttention
             || status.state == ExtensionStatus::State::Stopped) && (!entry.accountErrors.empty()
             || std::ranges::any_of(status.readiness, [](const auto &r) { return r.state == ExtensionReadiness::State::NeedsSignIn; }))) {
            status.state = ExtensionStatus::State::NeedsSignIn;
            if (!entry.accountErrors.empty()) status.lastError = entry.accountErrors.begin()->second;
        }
        status.cleanupError = entry.cleanupError;
        status.outboxBacklog += entry.totalPendingWrites();
        status.diagnosticCount = static_cast<int>(entry.diagnostics->entries().size());
        status.signInAvailable = hasSignInSlot && d->signInAvailable(entry) && (!entry.signIn || !entry.signIn->active());
        status.currentFingerprint = entry.manifest.fingerprint;
        status.approvedFingerprint = entry.approval.fingerprint;
        status.approvedVersion = entry.approval.version;
        status.accountLabel = entry.accountLabel;
        status.accountHandle = entry.accountHandle;
        status.accountAvatar = entry.accountAvatar;
        const auto *connRow = Impl::currentConnection(entry);
        const bool hasStoredFingerprint = !entry.approval.fingerprint.empty()
            || (connRow && !connRow->fingerprint.empty());
        const auto disk = inspectFiles && hasStoredFingerprint
            && (entry.manifest.valid || status.state == ExtensionStatus::State::NeedsUpdate)
            ? ExtensionManifestReader::read(entry.manifest.path, d->paths.dataRoot) : entry.manifest;
        if (disk.status.id == id && disk.status.state == ExtensionStatus::State::NeedsUpdate) {
            status.state = disk.status.state;
            status.lastError = disk.status.lastError;
            status.missingRequirements = disk.status.missingRequirements;
            status.signInAvailable = false;
        } else if (inspectFiles && !release.empty() && disk.valid
                   && entry.manifest.path == d->releases.manifest(id, release)
                   && !release.contains("probation") && !release.contains("restore_approval")
                   && !d->releases.verifyManagedFiles(id, release)) {
            status.state = ExtensionStatus::State::NeedsApproval;
            status.granted.clear();
            status.releaseTrust = std::string("Unverified");
            status.message = std::string("Managed files changed. Install a verified release again.");
        }
        const bool approvalDiffers = !entry.approval.fingerprint.empty()
            && entry.approval.fingerprint != disk.fingerprint;
        const bool connectionDiffers = connRow && !connRow->fingerprint.empty()
            && connRow->fingerprint != disk.fingerprint;
        status.updateAvailable = disk.valid && disk.status.id == id && !disk.fingerprint.empty()
            && (approvalDiffers || connectionDiffers);
        if (status.updateAvailable) {
            if (status.state == ExtensionStatus::State::NeedsUpdate
                || status.state == ExtensionStatus::State::Disabled) {
                status.state = ExtensionStatus::State::NeedsApproval;
                status.lastError.clear();
                status.missingRequirements.clear();
            }
            if (status.message.empty()) {
                status.message = std::string("Local extension files changed since approval. Approve changes to keep your saved account.");
            }
            status.version = disk.status.version;
            status.currentFingerprint = disk.fingerprint;
            status.capabilities = disk.status.capabilities;
            status.availableOptional = disk.status.availableOptional;
            status.optionalCapabilities = disk.status.optionalCapabilities;
            if (!entry.approval.requested.empty())
                status.capabilitiesChanged = requestedCapabilities(status) != entry.approval.requested;
            for (const auto &cap : status.availableOptional) {
                if (containsStr(entry.approval.capabilities, cap)) status.previousOptionalGrants.push_back(cap);
            }
            auto previous = entry.approval.capabilities;
            const auto requestedOpt = muzaiten::native::getStringList(entry.approval.requested, "optional");
            previous.insert(previous.end(), requestedOpt.begin(), requestedOpt.end());
            for (const auto &cap : status.capabilities) {
                if (!containsStr(entry.approval.capabilities, cap) && !containsStr(status.addedCapabilities, cap))
                    status.addedCapabilities.push_back(cap);
            }
            for (const auto &cap : status.availableOptional) {
                if (!containsStr(previous, cap) && !containsStr(status.addedCapabilities, cap))
                    status.addedCapabilities.push_back(cap);
            }
            status.hasMigratableSession = connRow != nullptr
                && (entry.approval.fingerprint.empty() || connRow->fingerprint == entry.approval.fingerprint)
                && !connRow->status.retired && !connRow->removed;
        }
        if (extensionCanInvokeActions(status.state) && !containsStr(status.granted, "actions")) status.actions.clear();
        for (const auto &row : entry.connections) {
            if (row.status.retired) {
                status.cleanupPending += static_cast<int>(row.credentials.size());
                if (row.legacyCredentials) ++status.cleanupUnindexed;
            }
            auto connection = row.status;
            connection.connected = entry.binding == connection.ref;
            if (connection.connected) {
                connection.work.active = entry.activeWork;
                connection.accountLabel = entry.accountLabel;
                connection.accountHandle = entry.accountHandle;
                connection.accountAvatar = entry.accountAvatar;
            }
            status.connections.push_back(std::move(connection));
        }
        statuses.push_back(std::move(status));
    }
    return statuses;
}
std::shared_ptr<const ServiceRoutingTable> ExtensionHost::serviceRouting() const
{
    return d && d->routingTable ? d->routingTable : ServiceRoutingTable::empty();
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::extensionSettings(const std::string &id) const
{
    if (d->shuttingDown) {
        return {false, std::string("unavailable"), std::string("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, std::string("invalid-request"), std::string("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, std::string("not-found"), std::string("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, std::string("needs-update"),
                    std::string("Extension requires a host update before settings can be inspected"), {}};
        }
        return {false, std::string("invalid-manifest"), std::string("Extension manifest is invalid"), {}};
    }
    const Json effective = d->effectiveSettingsFor(*entry);
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            effective,
            d->restartRequiredFor(*entry, effective),
        },
    };
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::setExtensionSettings(const std::string &id, const Json &values)
{
    if (d->shuttingDown) {
        return {false, std::string("unavailable"), std::string("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, std::string("invalid-request"), std::string("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, std::string("not-found"), std::string("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, std::string("needs-update"),
                    std::string("Extension requires a host update before settings can be changed"), {}};
        }
        return {false, std::string("invalid-manifest"), std::string("Extension manifest is invalid"), {}};
    }
    const auto validated = ExtensionSettings::validateUpdate(entry->manifest.status.settings, values);
    if (!validated) {
        return {false, std::string("invalid-request"), validated.error(), {}};
    }
    const Json existingStored = ExtensionSettings::loadStoredValues(d->settingsRoot, id);
    const Json beforeEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, existingStored);
    Json afterEffective = beforeEffective;
    if (!validated->empty()) {
        const Json merged = ExtensionSettings::mergeStoredValues(entry->manifest.status.settings, existingStored, *validated);
        std::string saveError;
        if (!ExtensionSettings::saveStoredValues(d->settingsRoot, id, merged, &saveError)) {
            return {false, std::string("storage-error"),
                    saveError.empty() ? std::string("Cannot save extension settings") : saveError, {}};
        }
        afterEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, merged);
    }
    if (beforeEffective != afterEffective) {
        extensionSettingsChanged(id);
    }
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            afterEffective,
            d->restartRequiredFor(*entry, afterEffective),
        },
    };
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::resetExtensionSettings(const std::string &id)
{
    if (d->shuttingDown) {
        return {false, std::string("unavailable"), std::string("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, std::string("invalid-request"), std::string("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, std::string("not-found"), std::string("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, std::string("needs-update"),
                    std::string("Extension requires a host update before settings can be reset"), {}};
        }
        return {false, std::string("invalid-manifest"), std::string("Extension manifest is invalid"), {}};
    }
    const Json beforeEffective = d->effectiveSettingsFor(*entry);
    std::string resetError;
    if (!ExtensionSettings::resetStoredValues(d->settingsRoot, id, &resetError)) {
        return {false, std::string("storage-error"),
                resetError.empty() ? std::string("Cannot reset extension settings") : resetError, {}};
    }
    const Json afterEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, Json::object());
    if (beforeEffective != afterEffective) {
        extensionSettingsChanged(id);
    }
    return {
        true,
        {},
        {},
        ExtensionSettingsSnapshot{
            id,
            entry->manifest.status.settings,
            afterEffective,
            d->restartRequiredFor(*entry, afterEffective),
        },
    };
}
bool ExtensionHost::setServiceRoute(const std::string &service, const std::string &extensionId)
{
    d->error.clear();
    if (d->shuttingDown) {
        d->error = std::string("Extension host is shutting down");
        return false;
    }
    const std::string trimmedService = muzaiten::native::trimUnicode(service);
    const std::string trimmedExt = muzaiten::native::trimUnicode(extensionId);
    if (!isValidServiceToken(trimmedService)) {
        d->error = std::string("Invalid service token");
        return false;
    }
    const std::string key = ServiceRoutingTable::settingPrefix + trimmedService;
    if (trimmedExt.empty()) {
        if (!d->settings.removeSetting(key)) {
            d->error = std::string("Cannot clear service route setting");
            return false;
        }
    } else {
        if (!isValidExtensionIdToken(trimmedExt)) {
            d->error = std::string("Invalid extension identifier");
            return false;
        }
        if (!d->settings.setSetting(key, trimmedExt)) {
            d->error = std::string("Cannot save service route setting");
            return false;
        }
    }
    d->refreshServiceRouting(true);
    return true;
}
std::string ExtensionHost::lastError() const { return d->error; }
ExtensionSecrets &ExtensionHost::nativeSecrets() { return d->secrets; }
ExtensionSecretStatus ExtensionHost::secretStatus() const { return d->secrets.status(); }
bool ExtensionHost::selectSecretBackend(ExtensionSecretBackend backend)
{
    if (d->shuttingDown) return false;
    if (d->secrets.status().backend == backend) return true;
    if (!d->settings.setSetting(secretBackendSetting, extensionSecretBackendName(backend))) return false;
    ++d->backendRevision;
    d->secrets.selectBackend(backend);
    return true;
}
ExtensionSecrets::VaultState ExtensionHost::secretVaultState() const { return d->secrets.vaultState(); }
bool ExtensionHost::secretVaultExists() const { return d->secrets.vaultExists(); }
void ExtensionHost::openSecretVault(bool create, ExtensionSecrets::Value passphrase)
{
    if (!d->shuttingDown) d->secrets.openVault(create, std::move(passphrase));
}
void ExtensionHost::lockSecretVault()
{
    if (!d->shuttingDown) d->secrets.lockVault();
}
void ExtensionHost::transferSecrets(const std::string &id, const ExtensionConnectionRef &connection,
                                    ExtensionSecretBackend source, ExtensionSecretBackend destination,
                                    bool removeVaultSource, std::shared_ptr<std::atomic_bool> cancelPermit,
                                    ExtensionSecrets::TransferReply reply)
{
    auto *entry = d->find(id);
    if (!entry || !d->currentSecretBinding(*entry, entry->generation, connection)) {
        reply({ExtensionSecrets::Result::Cancelled, {}});
        return;
    }
    if (!entry->secretBinding) entry->secretBinding = std::make_shared<std::atomic_bool>(true);
    const auto *row = Impl::currentConnection(*entry);
    const auto names = entry->manifest.secretSlots;
    std::vector<std::string> namesStd;
    namesStd.reserve(static_cast<std::size_t>(names.size()));
    for (const std::string &n : names) namesStd.push_back(n);
    const auto active = [permit = entry->secretBinding, cancelPermit] { return *permit && *cancelPermit; };
    d->recordCredentials(*row, names, destination,
        [this, id = id, fp = row->credentialFingerprint,
         connId = connection.id, namesStd = std::move(namesStd), source, destination,
         removeVaultSource, active, selection = d->backendRevision,
         reply = std::move(reply)](bool ok) mutable {
            if (!ok || !active() || selection != d->backendRevision) { reply({ExtensionSecrets::Result::Cancelled, {}}); return; }
            d->secrets.transfer(id, fp, connId, namesStd, source, destination, removeVaultSource, active, std::move(reply));
        });
}
bool ExtensionHost::setEnabled(const std::string &id, bool enabled, bool acknowledgeBacklog,
                               const std::vector<std::string> &optionalGrants)
{
    return setEnabledForFingerprint(id, enabled, acknowledgeBacklog, optionalGrants, {});
}
bool ExtensionHost::setEnabledForFingerprint(const std::string &id, bool enabled, bool acknowledgeBacklog,
                                              const std::vector<std::string> &optionalGrants, const std::string &updateFingerprint,
                                              bool deferStart)
{
    d->error.clear();
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { d->error = std::string("Extension is unavailable"); return false; }
    if (!d->initialized || !d->backlogsLoaded) { d->error = std::string("Extension report storage is not ready"); return false; }
    if (entry->updating || entry->checkingLaunch) { d->error = std::string("An extension update is in progress"); return false; }
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0 || !entry->delivered.empty()) && !acknowledgeBacklog) {
        d->error = std::string("Disabling retains pending reports; acknowledge the backlog explicitly"); return false;
    }
    if (enabled) {
        auto current = ExtensionManifestReader::read(entry->manifest.path, d->paths.dataRoot);
        if (d->recordIncompatibility(*entry, current)) { d->error = current.status.compatibilityMessage(); return false; }
        const auto release = releaseRecordFor(d->releases, id);
        if (!release.empty() && entry->manifest.path == d->releases.manifest(id, release)
            && !d->releases.verifyManagedFiles(id, release)) {
            d->error = std::string("Managed files changed. Install a verified release again.");
            return false;
        }
        if (!current.valid || current.status.id != id) { d->error = std::string("Extension manifest or executable is invalid"); return false; }
        if (entry->manifest.status.message == std::string("Duplicate extension identifier")) {
            d->error = std::string("Duplicate extension identifier"); return false;
        }
        if (!updateFingerprint.empty() && current.fingerprint != updateFingerprint) {
            d->error = std::string("Extension files changed during update approval");
            return false;
        }
        const auto *row = Impl::currentConnection(*entry);
        if ((!entry->approval.fingerprint.empty() && entry->approval.fingerprint != current.fingerprint
             && updateFingerprint != current.fingerprint) || (row && row->fingerprint != current.fingerprint)) {
            d->error = "Local extension files changed since approval. Use Approve changes in Manage extensions (or run muzaiten extensions update "
                + id + ") to keep your saved account.";
            return false;
        }
        Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
        if (entry->approval.fingerprint == current.fingerprint)
            for (const auto &cap : current.status.availableOptional)
                if (containsStr(entry->approval.capabilities, cap)) approval.capabilities.push_back(cap);
        for (const auto &cap : optionalGrants) {
            if (!containsStr(current.status.availableOptional, cap)) {
                d->error = std::string("Optional capability is unavailable for this extension"); return false;
            }
            if (!containsStr(approval.capabilities, cap)) approval.capabilities.push_back(cap);
        }
        current.status.granted = grantFor(current, approval);
        if (entry->enabled && !entry->blocked && !entry->approval.legacy
            && entry->manifest.status.state != ExtensionStatus::State::NeedsApproval
            && current.fingerprint == entry->approval.fingerprint && current.status.granted == entry->manifest.status.granted) return true;
        if (!d->pinReleaseApproval(*entry, current.fingerprint) || !saveApproval(d->settings, id, approval)) {
            d->error = std::string("Cannot save extension approval"); return false;
        }
        d->invalidateCatalogue(*entry, std::string("capability_denied"));
        d->clearCheckedProvenance(*entry);
        entry->approval = std::move(approval);
        const auto backlog = entry->manifest.status.outboxBacklog;
        const auto oldest = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(current);
        entry->manifest.status.outboxBacklog = backlog;
        entry->manifest.status.oldestUnackedMs = oldest;
        if (entry->disableStopTimer) {
            entry->disableStopTimer->stop();
            entry->disableStopTimer.reset();
        }
        d->invalidateSignIn(*entry);
        d->replaceProcess(*entry, std::string("Extension restarted after approval change"));
        d->clearBinding(*entry, std::string("connection_replaced"));
        entry->opening.reset();
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        entry->allowAfterRemoval = false;
        entry->blocked = false; entry->crashes.clear(); entry->retryAt = 0; entry->wakeFailed = false;
        entry->accountErrors.clear();
        entry->errorConnection.clear();
        d->mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
    } else {
        auto approval = entry->approval;
        approval.enabled = false;
        if (!saveApproval(d->settings, id, approval)) {
            d->error = std::string("Cannot save extension disablement"); return false;
        }
        const auto activeLeases = mapValues(entry->leases);
        const bool hadLeaseGrant = containsStr(entry->manifest.status.granted, "lease");
        const bool processReadyForRelease = hadLeaseGrant && !activeLeases.empty()
            && entry->process && entry->process->ready();
        // Send best-effort lease releases while the helper is still ready before revoking grants.
        if (processReadyForRelease) {
            for (const auto &lease : activeLeases) d->sendLeaseRelease(*entry, lease);
        }
        // Cancel every queued consumer for this extension.
        d->failPendingScoped(*entry, std::string("extension_unavailable"), std::string("Extension was disabled"));
        d->failIdleMediaRequests(*entry, std::string("extension_unavailable"), std::string("Extension was disabled"));
        d->failPendingTrackThumbs(id);
        entry->artworkRoot.reset();
        for (const auto reqId : mapKeys(d->requests)) {
            if (mapValue(d->requests, reqId) == id) d->cancel(reqId);
        }
        d->invalidateCatalogue(*entry, std::string("capability_denied"));
        d->clearCheckedProvenance(*entry);
        entry->approval = std::move(approval);
        entry->enabled = false;
        entry->helloRetries = 0;
        entry->manifest.status.granted.clear();
        entry->manifest.status.readiness.clear();
        d->invalidateSignIn(*entry);
        const bool clearWillNotify = entry->binding.has_value() || !entry->leases.empty();
        d->clearBinding(*entry, std::string("extension_disabled"));
        if (!clearWillNotify) d->invalidateLeases(*entry, {}, std::string("extension_disabled"));
        if (entry->manifest.status.state != ExtensionStatus::State::NeedsUpdate)
            entry->manifest.status.state = ExtensionStatus::State::Disabled;
        if (entry->process) {
            if (processReadyForRelease) {
                if (entry->disableStopTimer) {
                    entry->disableStopTimer->stop();
                    entry->disableStopTimer.reset();
                }
                const std::uint64_t gen = entry->generation;
                auto timer = std::make_unique<muzaiten::native::NativeTimer>(*d->loop);
                timer->setSingleShot(true);
                auto *timerPtr = timer.get();
                entry->disableStopTimer = std::move(timer);
                timerPtr->onTimeout([this, id, gen, timerPtr] {
                    auto *current = d->find(id);
                    if (current && current->disableStopTimer.get() == timerPtr) current->disableStopTimer.reset();
                    if (current && !current->enabled && current->generation == gen && current->process)
                        current->process->stop();
                });
                timerPtr->start(250);
            } else {
                entry->process->stop();
            }
        }
        if (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0)
            notice(std::string("Extension disabled; pending reports are retained"), 12000);
        extensionsChanged();
        d->tick();
        d->scheduleWakes();
        return true;
    }
    entry->enabled = true;
    entry->manifest.status.state = ExtensionStatus::State::Stopped;
    extensionsChanged();
    if (!deferStart) {
        d->tick();
        d->scheduleWakes();
    }
    return true;
}

bool ExtensionHost::onlineReleaseChecks() const
{
    return d->settings.setting("extensions/online-release-checks") == "1";
}

Json ExtensionHost::setAutoUpdate(const std::string &id, bool enabled)
{
    const auto statuses = extensionStatuses(id, false);
    if (id.empty() || statuses.size() != 1) return failure(std::string("Unknown extension"));
    const auto &status = statuses.front();
    if (status.releaseSource != "managed") return failure(std::string("Extension is locally managed"));
    if (!status.autoUpdateEligible) return failure(std::string("Auto-update requires a signed update channel"));
    if (!d->settings.setSetting("extensions/auto-update/" + id, enabled ? "1" : "0"))
        return failure(std::string("Could not save the auto-update setting"));
    if (enabled && onlineReleaseChecks()) d->pendingChecks.insert(id);
    else {
        d->pendingChecks.erase(id);
        d->pendingUpdates.erase(id);
    }
    extensionsChanged();
    return Json{{"ok", true}, {"id", id}, {"auto_update", enabled}};
}

bool ExtensionHost::setOnlineReleaseChecks(bool enabled)
{
    if (!d->settings.setSetting("extensions/online-release-checks", enabled ? "1" : "0")) return false;
    if (enabled) d->releaseTimer.start(0);
    else {
        d->releaseTimer.stop();
        d->pendingUpdates.clear();
        d->pendingChecks.clear();
        d->incompatibleChecked.clear();
        d->releases.cancelDownload();
        if (d->activationCheck && d->activationCheckIsRemote) d->activationCheck->cancel();
    }
    extensionsChanged();
    return true;
}

void ExtensionHost::releaseCommand(const std::string &operation, Json args, std::function<void(Json)> done)
{
    const bool remote = operation != "install";
    const Json *adoptVal = muzaiten::native::findField(args, "adopt_local");
    const Json *offlineVal = muzaiten::native::findField(args, "allow_offline_activation");
    if ((adoptVal && !adoptVal->is_boolean()) || (offlineVal && !offlineVal->is_boolean()))
        return done(failure(std::string("Invalid extension release option")));
    const bool adoptLocal = muzaiten::native::getBool(args, "adopt_local", false);
    const bool allowOfflineActivation = operation != std::string("automatic") && muzaiten::native::getBool(args, "allow_offline_activation", false);
    if (adoptLocal && remote)
        return done(failure(std::string("--adopt-local is only supported for local installs")));
    if (remote && !onlineReleaseChecks()) return done(failure(std::string("Online extension checks are off")));
    if (d->releaseBusy || d->shuttingDown) return done(failure(std::string("Extension release manager is busy")));
    if (operation != "check" && (!d->initialized || !d->backlogsLoaded))
        return done(failure(std::string("Extension report storage is not ready")));
    if (operation == "download" && muzaiten::native::getString(args, "id").empty())
        return done(failure(std::string("Select an extension to update")));
    std::deque<std::string> ids;
    std::vector<std::string> local;
    const auto selected = muzaiten::native::getString(args, "id");
    for (const auto &[id, entry] : d->entries) {
        const auto record = releaseRecordFor(d->releases, id);
        const bool managed = !record.empty() && (entry.manifest.valid || entry.manifest.status.state == ExtensionStatus::State::NeedsUpdate)
            && entry.manifest.path == d->releases.manifest(id, record);
        if (!managed) {
            if (!adoptLocal || fsPathExists(entry.manifest.path))
                local.push_back(id);
        }
        if (!remote || (!selected.empty() && selected != id)) continue;
        if (record.contains("probation") || record.contains("restore_approval")) {
            if (id == selected) return done(failure(std::string("Extension activation in progress")));
            continue;
        }
        if (!managed || muzaiten::native::getString(record, "trust") == "unsigned" || muzaiten::native::getString(record, "repository").empty()) {
            if (id == selected) return done(failure(managed ? std::string("Release needs a signed update channel") : std::string("Extension is locally managed")));
            continue;
        }
        ids.push_back(id);
    }
    if (remote && !selected.empty() && ids.empty()) return done(failure(std::string("Unknown extension")));
    if (operation == "install") ids.push_back(std::string());
    d->releaseBusy = true;
    // Advance asynchronously so one check covers every eligible publisher even when one is unavailable.
    auto next = std::make_shared<std::function<void()>>();
    const std::weak_ptr<std::function<void()>> weak = next;
    *next = [this, operation, args, adoptLocal, allowOfflineActivation, ids, local, weak, done, errors = std::vector<std::string>{}]() mutable {
        if (ids.empty() || d->shuttingDown || (operation != "install" && !onlineReleaseChecks())) {
            d->releaseBusy = false;
            d->scheduleAutoUpdate();
            if (!errors.empty()) return done(failure(joinStrings(errors, "\n")));
            return done(handleIpc(std::string("extensions-status"), args));
        }
        const auto id = std::move(ids.front());
        ids.pop_front();
        if (operation == "check") {
            d->pendingChecks.erase(id);
            if (needsCompatibilityReleaseCheck(id, d->autoEnabled(id))) d->incompatibleChecked.insert(id);
        }
        Json choices = args.is_object() ? args : Json::object();
        choices["id"] = id;
        const auto continuation = weak.lock();
        const bool automatic = operation == "automatic";
        d->releases.prepare(d->alive.token(), automatic ? std::string("download") : operation, choices, local,
            [this, id, choices, automatic, operation, adoptLocal, allowOfflineActivation, continuation, &errors, done](Json result) {
                const auto failed = [&](std::string message) {
                    errors.push_back(std::move(message));
                    (*continuation)();
                };
                const auto staged = muzaiten::native::getObjectOrEmpty(result, "record");
                const auto ext = muzaiten::native::getString(result, "id");
                const auto path = d->releases.manifest(ext, staged);
                const auto cleanupStaged = [this, ext, staged, path] {
                    if (path.empty()) return;
                    const auto active = releaseRecordFor(d->releases, ext);
                    if (muzaiten::native::getValue(active, "directory") != muzaiten::native::getValue(staged, "directory")
                        && muzaiten::native::getValue(active, "previous") != muzaiten::native::getValue(staged, "directory")) {
                        std::error_code rmEc;
                        std::filesystem::remove_all(std::filesystem::path(path).parent_path(), rmEc);
                    }
                };
                auto discardInactive = muzaiten::native::makeScopeGuard(cleanupStaged);
                if (d->shuttingDown || (operation != "install" && !onlineReleaseChecks())
                    || (automatic && !d->autoEnabled(id)))
                    return failed(std::string("Release operation canceled"));
                if (result.contains("error")) {
                    const auto reason = muzaiten::native::getString(result, "error");
                    if (operation != "install" && d->autoEnabled(id)) {
                        auto prior = releaseRecordFor(d->releases, id);
                        prior.erase("review_digest");
                        prior["auto_reason"] = truncateCodePoints(reason, 512);
                        d->releases.save(id, prior);
                        extensionsChanged();
                    }
                    return failed(reason);
                }
                auto record = releaseRecordFor(d->releases, ext);
                if (result.contains("observed")) {
                    const auto observed = muzaiten::native::getObjectOrEmpty(result, "observed");
                    for (auto it = observed.begin(); it != observed.end(); ++it) record[it.key()] = it.value();
                    record.erase("auto_reason");
                    record.erase("review_digest");
                    const auto available = muzaiten::native::getObjectOrEmpty(record, "available");
                    const auto version = muzaiten::native::getString(available, "version");
                    if (operation == "check" && d->autoEnabled(ext) && !version.empty()
                        && muzaiten::native::getString(available, "hold").empty() && version != muzaiten::native::getString(record, "failed_version")) {
                        d->pendingUpdates.insert(ext);
                        if (auto *e = d->find(ext); e && d->mediaBusy(*e))
                            record["auto_reason"] = "Deferred until playback is idle";
                    } else d->pendingUpdates.erase(ext);
                    if (!d->releases.save(ext, record)) return failed(std::string("Could not save the release observation"));
                    extensionsChanged();
                    if (result.contains("hold")) return failed(muzaiten::native::getString(result, "hold"));
                    return (*continuation)();
                }
                const auto prior = record;
                if ((automatic && muzaiten::native::getValue(staged, "installed_digest") != muzaiten::native::getValue(prior, "highest_digest"))
                    || (choices.contains("expected_digest") && muzaiten::native::getValue(staged, "installed_digest") != muzaiten::native::getValue(choices, "expected_digest")))
                    return failed(std::string("Release changed. Check for updates again."));
                auto *entry = d->find(ext);
                if (prior.contains("probation") || prior.contains("restore_approval"))
                    return failed(std::string("Extension activation in progress"));
                if (path.empty() || !d->releases.verifyManagedFiles(ext, staged))
                    return failed(std::string("Invalid staged extension files"));
                record = staged;
                auto manifest = ExtensionManifestReader::read(path, d->paths.dataRoot);
                if (adoptLocal) {
                    if (!prior.empty())
                        return failed(std::string("Extension is already managed"));
                    if (d->hasLocalManifestOnDisk(ext))
                        return failed(std::string("Remove the local extension manifest before adopting a managed release"));
                    if (d->settings.setting(approvalKey(ext)).empty())
                        return failed(std::string("No local approval found to adopt"));
                } else if (automatic) {
                    std::string hold, reviewDigest;
                    if (!entry || !entry->approval.enabled || entry->approval.fingerprint.empty()
                        || entry->approval.fingerprint != muzaiten::native::getString(prior, "approved_files"))
                        hold = std::string("Explicit extension approval required");
                    else if (muzaiten::native::getValue(prior, "fingerprint") != muzaiten::native::getValue(record, "fingerprint")
                             || muzaiten::native::getValue(prior, "trust") != muzaiten::native::getValue(record, "trust"))
                        hold = std::string("Publisher key changed. Confirm the new fingerprint explicitly.");
                    else if (muzaiten::native::getValue(prior, "failed_version") == muzaiten::native::getValue(record, "version"))
                        hold = std::string("Previous automatic activation failed");
                    else if (manifest.status.state == ExtensionStatus::State::NeedsUpdate)
                        hold = manifest.status.compatibilityMessage();
                    else if (!manifest.valid) hold = std::string("Invalid staged extension manifest");
                    else {
                        const auto added = unreviewedCapabilities(manifest.status, entry->approval);
                        if (!added.empty()) {
                            hold = std::string("Approve new capabilities: ") + joinStrings(added, ", ");
                            reviewDigest = muzaiten::native::getString(record, "installed_digest");
                        } else if (d->mediaBusy(*entry) || entry->opening || entry->removing || entry->updating) {
                            d->pendingUpdates.insert(ext);
                            hold = std::string("Deferred until the extension is idle");
                        }
                    }
                    if (!hold.empty()) {
                        auto observation = prior;
                        observation["auto_reason"] = hold;
                        if (!reviewDigest.empty()) observation["review_digest"] = reviewDigest;
                        if (!d->releases.save(ext, observation)) return failed(std::string("Could not save the automatic update hold"));
                        extensionsChanged();
                        return (*continuation)();
                    }
                }
                if (path.empty() || !manifest.valid || manifest.status.id != ext
                    || manifest.status.version != muzaiten::native::getString(record, "version"))
                    return failed(std::string("Invalid staged extension manifest"));
                if (!adoptLocal && (!entry || (prior.empty() && entry->manifest.path.empty()))
                    && !d->settings.setting(approvalKey(ext)).empty())
                    return failed(std::string("Extension ID already has a locally managed approval. Remove the local manifest and pass --adopt-local to migrate."));
                if (entry && (entry->updating || entry->opening || entry->removing))
                    return failed(std::string("Extension approval or connection is changing"));
                record["approved_files"] = manifest.fingerprint;
                const auto trust = muzaiten::native::getString(record, "trust");
                Json receipt = {{"ok", true}, {"accepted", true}, {"id", ext}, {"source", "managed"},
                    {"version", muzaiten::native::getValue(record, "version")},
                    {"trust", trust == "unsigned" ? std::string("Unverified") : trust}};

                bool shouldActivate = false;
                bool adoptingEnabled = false;
                std::string priorApprovalRaw;
                Approval adoptedApproval;

                if (adoptLocal) {
                    priorApprovalRaw = d->settings.setting(approvalKey(ext));
                    adoptedApproval = readApproval(priorApprovalRaw);
                    std::vector<std::string> added;
                    if (adoptedApproval.enabled) {
                        added = unreviewedCapabilities(manifest.status, adoptedApproval);
                    }
                    if (!adoptedApproval.enabled || adoptedApproval.fingerprint.empty() || !added.empty()) {
                        if (!added.empty()) {
                            record["auto_reason"] = std::string("Approve new capabilities: ") + joinStrings(added, ", ");
                            copyField(record, "review_digest", record, "installed_digest");
                        }
                        if (!d->releases.save(ext, record))
                            return failed(std::string("Could not activate the verified release"));
                        if (!entry) entry = &d->entries[ext];
                        if (entry->process) d->replaceProcess(*entry, std::string("Local extension replaced by managed release"));
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->approval = adoptedApproval;
                        entry->enabled = false;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        if (!added.empty()) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message = std::string("Approve new capabilities: ") + joinStrings(added, ", ");
                            receipt["review_required"] = true;
                            receipt["added_capabilities"] = muzaiten::native::toJsonStringArray(added);
                        } else {
                            entry->manifest.status.state = ExtensionStatus::State::Disabled;
                        }
                        extensionsChanged();
                        d->releaseBusy = false;
                        d->scheduleAutoUpdate();
                        done(receipt);
                        return;
                    }
                    shouldActivate = true;
                    adoptingEnabled = true;
                } else if (entry && entry->approval.enabled && !entry->approval.fingerprint.empty()
                           && !prior.empty()
                           && entry->approval.fingerprint == muzaiten::native::getString(prior, "approved_files")) {
                    shouldActivate = true;
                    priorApprovalRaw = d->settings.setting(approvalKey(ext));
                }

                if (!shouldActivate) {
                    if (!d->releases.save(ext, record))
                        return failed(std::string("Could not activate the verified release"));
                    if (!entry) entry = &d->entries[ext];
                    const auto backlog = entry->manifest.status.outboxBacklog;
                    const auto oldest = entry->manifest.status.oldestUnackedMs;
                    entry->helloRetries = 0;
                    entry->manifest = std::move(manifest);
                    entry->manifest.status.outboxBacklog = backlog;
                    entry->manifest.status.oldestUnackedMs = oldest;
                    if (entry->approval.enabled && !entry->approval.fingerprint.empty()
                        && entry->approval.fingerprint != entry->manifest.fingerprint) {
                        entry->enabled = false;
                        entry->manifest.status.granted.clear();
                        entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                    }
                    extensionsChanged();
                    d->releaseBusy = false;
                    d->scheduleAutoUpdate();
                    done(receipt);
                    return;
                }

                auto activateStaged = [this, id, ext, operation, automatic, adoptingEnabled, prior, record,
                                       staged, path, manifest, priorApprovalRaw, adoptedApproval, receipt,
                                       cleanupStaged, continuation, &errors, done]() mutable {
                    if (d->shuttingDown || (operation != "install" && !onlineReleaseChecks())
                        || (automatic && !d->autoEnabled(id))) {
                        cleanupStaged();
                        errors.push_back(std::string("Release operation canceled"));
                        (*continuation)();
                        return;
                    }
                    if (releaseRecordFor(d->releases, ext) != prior) {
                        cleanupStaged();
                        errors.push_back(std::string("Extension release changed during activation check"));
                        (*continuation)();
                        return;
                    }
                    auto *currentEntry = d->find(ext);
                    if (automatic && (!currentEntry || d->mediaBusy(*currentEntry) || currentEntry->opening
                                      || currentEntry->removing || currentEntry->updating)) {
                        cleanupStaged();
                        if (currentEntry) {
                            d->pendingUpdates.insert(ext);
                            auto observation = prior;
                            observation["auto_reason"] = "Deferred until the extension is idle";
                            d->releases.save(ext, observation);
                            extensionsChanged();
                        }
                        (*continuation)();
                        return;
                    }
                    if (currentEntry && (currentEntry->updating || currentEntry->opening || currentEntry->removing)) {
                        cleanupStaged();
                        errors.push_back(std::string("Extension approval or connection is changing"));
                        (*continuation)();
                        return;
                    }
                    if (adoptingEnabled) {
                        record["probation"] = Json{{"adopt_local", true}, {"approval", priorApprovalRaw}};
                        record["migrate_from"] = adoptedApproval.fingerprint;
                    } else {
                        record["probation"] = Json{{"record", prior}, {"approval", priorApprovalRaw}};
                        if (currentEntry && currentEntry->approval.enabled && !currentEntry->approval.fingerprint.empty())
                            record["migrate_from"] = currentEntry->approval.fingerprint;
                    }
                    const muzaiten::native::Deadline launchDeadline(d->timing.launchProbationMs);
                    if (!d->releases.save(ext, record)) {
                        if (releaseRecordFor(d->releases, ext) == record)
                            d->rollbackRelease(ext, std::string("activation_failed"));
                        else
                            cleanupStaged();
                        errors.push_back(std::string("Could not activate the verified release"));
                        (*continuation)();
                        return;
                    }
                    if (!currentEntry) currentEntry = &d->entries[ext];
                    if (currentEntry->manifest.status.id.empty()) currentEntry->manifest.status.id = ext;
                    if (currentEntry->manifest.status.name.empty())
                        currentEntry->manifest.status.name = manifest.status.name;
                    if (adoptingEnabled) {
                        currentEntry->approval = adoptedApproval;
                        currentEntry->manifest.status.message.clear();
                    }
                    // Approval re-reads the verified candidate and rebinds the active account in the outbox transaction.
                    currentEntry->manifest.path = path;
                    approveUpdateInternal(ext, {}, true, [this, ext, automatic, launchDeadline, done, receipt](bool ok, std::string reason) {
                        if (d->shuttingDown) {
                            d->releaseBusy = false;
                            done(failure(std::string("Release operation canceled")));
                            return;
                        }
                        if (automatic) {
                            if (ok) d->checkLaunch(ext, launchDeadline);
                            else d->rollbackRelease(ext, std::string("approval_failed"));
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            done(ok ? receipt : failure(reason));
                            return;
                        }
                        if (!ok) {
                            d->pendingLaunchCompletions.insert_or_assign(ext, [this, done, reason](bool, std::string) {
                                d->releaseBusy = false;
                                d->scheduleAutoUpdate();
                                done(failure(reason));
                            });
                            d->rollbackRelease(ext, std::string("approval_failed"));
                            return;
                        }
                        d->pendingLaunchCompletions.insert_or_assign(ext, [this, done, receipt](bool launchOk, std::string launchCode) {
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            if (launchOk) {
                                done(receipt);
                            } else if (launchCode == std::string("canceled")) {
                                done(failure(std::string("Release operation canceled")));
                            } else {
                                done(failure(std::string("Extension update rolled back (") + launchCode + std::string(")")));
                            }
                        });
                        d->checkLaunch(ext, launchDeadline);
                    });
                };

                discardInactive.dismiss();
                if (!manifest.activationCheck.declared) {
                    activateStaged();
                    return;
                }

                d->activationCheck = std::make_unique<ExtensionActivationCheckRunner>(d->loop);
                d->activationCheckIsRemote = (operation != std::string("install"));
                const std::string stagedExecutable = manifest.status.executable;
                const ExtensionActivationCheck checkSpec = manifest.activationCheck;
                d->activationCheck->start(stagedExecutable, checkSpec, d->timing.activationCheckTimeoutOverrideMs,
                    [this, id, ext, operation, automatic, allowOfflineActivation, prior, staged,
                     cleanupStaged, activateStaged = std::move(activateStaged), continuation, &errors]
                    (ExtensionActivationCheckResult checkResult) mutable {
                        d->activationCheckIsRemote = false;
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Canceled
                            || d->shuttingDown || (operation != "install" && !onlineReleaseChecks())
                            || (automatic && !d->autoEnabled(id))) {
                            cleanupStaged();
                            errors.push_back(std::string("Release operation canceled"));
                            (*continuation)();
                            return;
                        }
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Deferred
                            && !allowOfflineActivation) {
                            cleanupStaged();
                            if (!prior.empty()) {
                                auto deferred = prior;
                                copyField(deferred, "highest", staged, "highest");
                                copyField(deferred, "highest_digest", staged, "highest_digest");
                                Json avail = {{"hold", ""}};
                                copyField(avail, "version", staged, "version");
                                deferred["available"] = std::move(avail);
                                deferred["auto_reason"] = deferredSelfCheckReasonText(checkResult.reason);
                                deferred.erase("review_digest");
                                d->releases.save(ext, deferred);
                                extensionsChanged();
                            }
                            if (!automatic) {
                                errors.push_back(std::string("Offline: activation self-check deferred (")
                                              + checkResult.reason + std::string(")"));
                            }
                            (*continuation)();
                            return;
                        }
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Failed) {
                            cleanupStaged();
                            const std::string rollbackCode = checkResult.rollbackReason.empty()
                                ? std::string("self_check_failed") : checkResult.rollbackReason;
                            if (!prior.empty()) {
                                auto rejected = prior;
                                copyField(rejected, "highest", staged, "highest");
                                copyField(rejected, "highest_digest", staged, "highest_digest");
                                copyField(rejected, "failed_version", staged, "version");
                                rejected["rollback_reason"] = rollbackCode;
                                rejected["available"] = Json::object();
                                rejected.erase("auto_reason");
                                rejected.erase("review_digest");
                                rejected.erase("migrate_from");
                                d->releases.save(ext, rejected);
                                extensionsChanged();
                            }
                            if (!automatic) {
                                errors.push_back(std::string("Activation self-check failed (") + rollbackCode + std::string(")"));
                            }
                            (*continuation)();
                            return;
                        }
                        activateStaged();
                    });
            });
    };
    (*next)();
}

void ExtensionHost::approveUpdate(const std::string &id, const std::vector<std::string> &optionalGrants,
                                  std::function<void(bool, std::string)> done)
{
    approveUpdateInternal(id, optionalGrants, false, std::move(done));
}

void ExtensionHost::approveUpdateInternal(const std::string &id, const std::vector<std::string> &optionalGrants,
                                          bool deferStart, std::function<void(bool, std::string)> done)
{
    const auto finish = [done = std::move(done)](bool ok, std::string message) {
        if (done) done(ok, std::move(message));
    };
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { finish(false, std::string("Extension is unavailable")); return; }
    if (!d->initialized || !d->backlogsLoaded) { finish(false, std::string("Extension report storage is not ready")); return; }
    if (entry->updating) { finish(false, std::string("An update for this extension is already in progress")); return; }

    auto current = ExtensionManifestReader::read(entry->manifest.path, d->paths.dataRoot);
    if (d->recordIncompatibility(*entry, current)) { finish(false, current.status.compatibilityMessage()); return; }
    const auto release = releaseRecordFor(d->releases, id);
    if (!release.empty() && entry->manifest.path == d->releases.manifest(id, release)
        && !d->releases.verifyManagedFiles(id, release)) {
        finish(false, std::string("Managed files changed. Install a verified release again."));
        return;
    }
    if (!current.valid || current.status.id != id) {
        finish(false, std::string("Extension manifest or executable is invalid"));
        return;
    }
    if (entry->manifest.status.message == std::string("Duplicate extension identifier")) {
        finish(false, std::string("Duplicate extension identifier"));
        return;
    }

    Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
    for (const auto &cap : current.status.availableOptional)
        if (containsStr(entry->approval.capabilities, cap)) approval.capabilities.push_back(cap);
    for (const auto &cap : optionalGrants) {
        if (!containsStr(current.status.availableOptional, cap)) {
            finish(false, std::string("Optional capability is unavailable for this extension"));
            return;
        }
        if (!containsStr(approval.capabilities, cap)) approval.capabilities.push_back(cap);
    }
    current.status.granted = grantFor(current, approval);

    const auto *row = Impl::currentConnection(*entry);
    std::string oldFingerprint = entry->approval.fingerprint;
    if (oldFingerprint.empty() && row && !row->fingerprint.empty() && row->fingerprint != current.fingerprint) {
        oldFingerprint = row->fingerprint;
    }
    if (oldFingerprint.empty() || oldFingerprint == current.fingerprint) {
        finish(false, std::string("No pending extension update"));
        return;
    }
    if (entry->opening || entry->removing) {
        finish(false, std::string("The account connection is changing"));
        return;
    }
    if (!row || row->fingerprint == current.fingerprint) {
        std::vector<std::string> retained;
        for (const auto &cap : current.status.availableOptional)
            if (containsStr(approval.capabilities, cap)) retained.push_back(cap);
        const bool ok = setEnabledForFingerprint(id, true, false, retained, current.fingerprint, deferStart);
        if (ok && !release.empty()
            && muzaiten::native::getValue(release, "review_digest") == muzaiten::native::getValue(release, "installed_digest")
            && !release.contains("probation")) {
            auto cleaned = releaseRecordFor(d->releases, id);
            cleaned.erase("review_digest");
            cleaned.erase("auto_reason");
            d->releases.save(id, cleaned);
            extensionsChanged();
        }
        finish(ok, ok ? std::string() : d->error);
        return;
    }
    if (row->fingerprint != oldFingerprint) {
        finish(false, std::string("Saved connection does not match the approved extension"));
        return;
    }
    if (!d->pinReleaseApproval(*entry, current.fingerprint)) {
        finish(false, std::string("Cannot save extension approval"));
        return;
    }
    const ExtensionConnectionRef oldRef = row->status.ref;
    const std::string newFingerprint = current.fingerprint;
    entry->updating = true;
    d->invalidateSecretBinding(*entry);
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    op.extension = id;
    op.fingerprint = oldFingerprint;
    op.newFingerprint = newFingerprint;
    op.ref = oldRef;
    d->outbox.connections(std::move(op),
        [this, id, approval, current = std::move(current), deferStart, finish]
        (std::vector<ExtensionStoredConnection> rows, std::string code) mutable {
            auto *e = d->find(id);
            if (!e || d->shuttingDown) { finish(false, std::string("Extension is unavailable")); return; }
            e->updating = false;
            if (!code.empty()) {
                finish(false, "Could not carry over saved session (" + code + ")");
                return;
            }
            e->connections = std::move(rows);
            if (!saveApproval(d->settings, id, approval)) {
                finish(false, std::string("Cannot save extension approval"));
                return;
            }
            d->invalidateCatalogue(*e, std::string("capability_denied"));
            d->clearCheckedProvenance(*e);
            e->approval = std::move(approval);
            const auto backlog = e->manifest.status.outboxBacklog;
            const auto oldest = e->manifest.status.oldestUnackedMs;
            e->manifest = std::move(current);
            e->manifest.status.outboxBacklog = backlog;
            e->manifest.status.oldestUnackedMs = oldest;
            if (e->disableStopTimer) {
                e->disableStopTimer->stop();
                e->disableStopTimer.reset();
            }
            d->invalidateSignIn(*e);
            d->replaceProcess(*e, std::string("Extension restarted after update"));
            d->clearBinding(*e, std::string("connection_replaced"));
            e->opening.reset();
            e->reopenOnly.reset();
            e->reopenRejected = false;
            e->allowAfterRemoval = false;
            e->blocked = false; e->crashes.clear(); e->retryAt = 0; e->wakeFailed = false;
            e->accountErrors.clear();
            e->errorConnection.clear();
            d->mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
            e->enabled = true;
            e->manifest.status.state = ExtensionStatus::State::Stopped;
            auto activeRelease = releaseRecordFor(d->releases, id);
            if (!activeRelease.empty()
                && muzaiten::native::getValue(activeRelease, "review_digest") == muzaiten::native::getValue(activeRelease, "installed_digest")
                && !activeRelease.contains("probation")) {
                activeRelease.erase("review_digest");
                activeRelease.erase("auto_reason");
                d->releases.save(id, activeRelease);
            }
            const auto *migrated = Impl::currentConnection(*e);
            if (!deferStart && migrated && containsStr(e->manifest.status.granted, "connections") && migrated->fingerprint == e->manifest.fingerprint) {
                d->start(*e, migrated->status.ref);
            }
            extensionsChanged();
            if (!deferStart) {
                d->tick();
                d->scheduleWakes();
            }
            finish(true, {});
        });
}

Async::RequestId ExtensionHost::listAccounts(const std::string &id,
                                             std::function<void(Async::Result<std::vector<ExtensionAccountEntry>>)> done)
{
    return d->request(id, std::string("accounts.list"), Json::object(),
        [this, id, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<std::vector<ExtensionAccountEntry>> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                std::vector<ExtensionAccountEntry> accounts;
                std::unordered_map<std::string, ExtensionArtworkDescriptor> listedAvatars;
                const auto topActiveAvatar = ExtensionArtworkDescriptor::parse(
                    muzaiten::native::getValue(*reply.value, "active_avatar"));
                if (topActiveAvatar) listedAvatars.insert_or_assign(topActiveAvatar->ref, *topActiveAvatar);
                std::optional<ExtensionArtworkDescriptor> activeRowAvatar;
                std::string activeLabel, activeHandle;
                bool hasActiveRow = false;
                for (const auto &obj : muzaiten::native::getArrayOrEmpty(*reply.value, "accounts")) {
                    if (!obj.is_object()) continue;
                    ExtensionAccountEntry entry;
                    entry.id = muzaiten::native::getString(obj, "id");
                    entry.label = truncateCodePoints(plainText(muzaiten::native::getString(obj, "label")), 120);
                    entry.handle = truncateCodePoints(plainText(muzaiten::native::getString(obj, "handle")), 120);
                    entry.active = muzaiten::native::getBool(obj, "active", false);
                    entry.isBrand = muzaiten::native::getBool(obj, "is_brand", false);
                    entry.avatar = ExtensionArtworkDescriptor::parse(muzaiten::native::getValue(obj, "avatar"));
                    if (!entry.label.empty() || !entry.id.empty()) {
                        if (entry.avatar) listedAvatars.insert_or_assign(entry.avatar->ref, *entry.avatar);
                        if (entry.active) {
                            hasActiveRow = true;
                            activeLabel = entry.label;
                            activeHandle = entry.handle;
                            if (entry.avatar) activeRowAvatar = entry.avatar;
                        }
                        accounts.push_back(std::move(entry));
                    }
                }
                if (auto *e = d->find(id)) {
                    const auto echoed = ExtensionConnectionRef::read(*reply.value);
                    const bool bindingMatches = e->binding && (!echoed || *echoed == *e->binding);
                    if (bindingMatches) {
                        const auto nextActiveAvatar = topActiveAvatar ? topActiveAvatar : activeRowAvatar;
                        bool changed = false;
                        if (hasActiveRow && (e->accountLabel != activeLabel || e->accountHandle != activeHandle)) {
                            e->accountLabel = activeLabel;
                            e->accountHandle = activeHandle;
                            changed = true;
                        }
                        if (e->accountAvatar != nextActiveAvatar) {
                            e->accountAvatar = nextActiveAvatar;
                            changed = true;
                        }
                        e->listedAccountAvatars = std::move(listedAvatars);
                        d->retireUnauthorizedAccountAvatars(*e);
                        if (changed) extensionsChanged();
                    }
                }
                result.value = std::move(accounts);
            }
            if (done) done(std::move(result));
        });
}

Async::RequestId ExtensionHost::switchAccount(const std::string &id, const std::string &accountId,
                                              const std::string &label, const std::string &handle,
                                              std::function<void(Async::Result<Json>)> done)
{
    if (accountId == ExtensionCatalogue::extensionOwnerAccountToken) {
        if (done) {
            d->post([done = std::move(done)]() mutable {
                done({0, 0, Async::Status::Failed, {},
                      {"invalid_connection", "Reserved account identifier"}});
            });
        }
        return 0;
    }
    Json params = {{"account_id", accountId}};
    if (!label.empty()) params["label"] = label;
    if (!handle.empty()) params["handle"] = handle;
    return d->request(id, std::string("accounts.switch"), params,
        [this, id, label, handle, done = std::move(done)](Async::Result<Json> reply) mutable {
            if (reply.ok()) {
                if (auto *e = d->find(id)) {
                    const auto echoed = ExtensionConnectionRef::read(*reply.value);
                    if (!echoed || e->binding == echoed) {
                        const std::string nextLabel = truncateCodePoints(plainText(muzaiten::native::getString(*reply.value, "account_label")), 120);
                        const std::string nextHandle = truncateCodePoints(plainText(muzaiten::native::getString(*reply.value, "account_handle")), 120);
                        const auto nextAvatar = e->binding
                            ? ExtensionArtworkDescriptor::parse(muzaiten::native::getValue(*reply.value, "account_avatar"))
                            : std::nullopt;
                        e->accountLabel = nextLabel.empty() ? label : nextLabel;
                        e->accountHandle = nextHandle.empty() ? handle : nextHandle;
                        e->accountAvatar = nextAvatar;
                        d->retireUnauthorizedAccountAvatars(*e);
                        extensionsChanged();
                    }
                }
            }
            if (done) done(std::move(reply));
        });
}
bool ExtensionHost::beginSignIn(const std::string &id, const ExtensionConnectionRef &connection, const std::string &owner)
{
    auto *entry = d->find(id);
    if (!entry || !d->signInAvailable(*entry) || entry->binding != connection || owner.empty()
        || (entry->signIn && entry->signIn->active())) return false;
    if (!d->signInSlotAvailable()) return false;
    if (entry->signIn) {
        auto dead = std::move(entry->signIn);
        d->loop->post([dead = std::move(dead)]() mutable { dead.reset(); });
    }
    entry->signIn = std::make_shared<ExtensionAuth>(*entry->process, connection, entry->manifest.status.name, owner,
        ++d->nextRequest, [this, id, connection, entry] {
            entry->idleSince = now();
            if (entry->signIn && entry->signIn->view().state == ExtensionSignIn::State::Finished) {
                entry->accountErrors.clear();
                entry->errorConnection.clear();
                d->refreshServiceRouting(true);
                d->mediaResolver.notifySourceReadinessChanged(id, connection.id, true, {}, {});
            }
            extensionsChanged();
            signInChanged(id);
        }, d->loop);
    entry->signIn->begin();
    extensionsChanged();
    signInChanged(id);
    return true;
}
ExtensionSignIn::View ExtensionHost::signInView(const std::string &id, const std::string &owner) const
{
    if (const auto *signIn = d->ownedSignIn(id, owner)) return signIn->view();
    return {};
}
void ExtensionHost::cancelSignIn(const std::string &id, const std::string &owner)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->end(ExtensionSignIn::State::Cancelled);
}
void ExtensionHost::answerSignIn(const std::string &id, const std::string &owner, const std::string &ticket, const std::string &value)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->answer(ticket, value);
}
std::shared_ptr<ExtensionSignIn::Launch> ExtensionHost::prepareSignInLaunch(const std::string &id, const std::string &owner,
                                                                        const std::string &ticket)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) return signIn->prepareLaunch(ticket);
    return {};
}
void ExtensionHost::signInLaunched(const std::string &id, const std::string &owner, const std::string &ticket, bool opened)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->launched(ticket, opened);
}

MediaResolver &ExtensionHost::resolver() { return d->mediaResolver; }
bool ExtensionHost::isStorageHealthy() const
{
    return d->initialized && d->backlogsLoaded && d->storageHealthy && !d->outboxClosed;
}
bool ExtensionHost::canAdmitReportablePlayback(const std::string &extensionId, std::string *errorOut) const
{
    return d->canAdmitReportablePlayback(extensionId, errorOut);
}
void ExtensionHost::setQueueBridge(ExtensionQueueBridge bridge)
{
    d->queueBridge = std::move(bridge);
}
void ExtensionHost::correlateSessionListen(const std::string &extensionId, const std::string &sessionId,
                                           const std::string &listenId, const std::string &recordingId,
                                           const std::string &occurrenceId, const std::string &connectionId,
                                           std::function<void(bool, std::string)> done)
{
    if (d->outboxClosing || extensionId.empty() || sessionId.empty() || listenId.empty()) {
        if (done) done(false, std::string("storage_unavailable"));
        return;
    }
    ExtensionSessionListen row{extensionId, sessionId, listenId, recordingId, occurrenceId, connectionId, now()};
    d->outbox.correlateListen(std::move(row), [this, done = std::move(done)](bool ok, std::string problem) mutable {
        if (!ok) {
            d->shutdownStorageClean = false;
            if (problem != std::string("listen_correlation_conflict")) d->storageFailure(problem);
        }
        if (done) done(ok, std::move(problem));
    });
}
void ExtensionHost::recordSessionEvent(const PlaybackSessionEvent &event)
{
    if (!event.alreadyDurable) d->appendReport(event, {});
}
void ExtensionHost::shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done,
                             CorrelationDrain drainCorrelations)
{
    if (d->shuttingDown) {
        if (done) d->shutdownDone.push_back(std::move(done));
        if (!d->shutdownStarting) d->checkShutdown();
        return;
    }
    d->shuttingDown = true;
    // Defer checkShutdown() until teardown state (deadline, drains, helper
    // stops) is initialized so synchronous signals emitted during setup cannot
    // observe a premature shutdown completion.
    d->shutdownStarting = true;
    if (done) d->shutdownDone.push_back(std::move(done));
    const std::int64_t budgetMs = std::max<std::int64_t>(0, budget.count());
    d->shutdownDeadline = d->monotonicNow() + budgetMs;
    d->correlationsDrained = !drainCorrelations;

    d->refreshPlaybackArtwork();
    d->waitingPlaybackCover = {};
    d->playbackCoverOfferFresh = false;
    d->playbackCoverRgba.clear();
    d->playbackCoverSha256.reset();
    d->playbackCoverFailureCode.clear();
    d->failPlaybackThumbWaiters(std::string("canceled"));
    if (const auto pending = std::exchange(d->playbackCoverRequest, 0)) d->abandonArtwork(pending, std::string("canceled"));
    d->abandonNavigationArtwork(this, std::string("canceled"));
    for (auto &[id, entry] : d->entries) d->clearLibraryCursors(entry);
    for (const auto &route : mapKeys(d->catalogueRoutes)) d->failCatalogueRoute(route, 0, std::string("extension_unavailable"));
    d->readinessInvalidatedRoutes.clear();
    d->secrets.stop();
    d->releaseTimer.stop();
    d->autoDispatch.stop();
    d->releases.cancelDownload();
    d->keepUpdateRetryable();
    if (d->activationCheck) d->activationCheck->cancel();
    const auto pendingLaunches = std::exchange(d->pendingLaunchCompletions, {});
    for (const auto &[k, cb] : pendingLaunches) {
        if (cb) cb(false, std::string("canceled"));
    }
    d->maintenance.stop();
    d->wakeTimer.stop();

    bool hasPermittedDrain = false;
    for (auto &[id, entry] : d->entries) {
        d->invalidateCatalogue(entry, std::string("canceled"));
        d->invalidateSignIn(entry);
        if (budgetMs > 0 && entry.enabled && entry.process && entry.process->ready()) {
            const auto activeLeases = mapValues(entry.leases);
            if (!activeLeases.empty() && containsStr(entry.manifest.status.granted, "lease")) {
                for (const auto &lease : activeLeases) d->sendLeaseRelease(entry, lease);
                entry.leases.clear();
                hasPermittedDrain = true;
            }
            if (containsStr(entry.manifest.status.granted, "playback.report")
                && (Impl::reportWork(entry) || entry.pendingWrites > 0
                    || entry.hasDrainableReportAppends()
                    || !entry.delivered.empty() || entry.ackWriting)) {
                hasPermittedDrain = true;
            }
        }
    }

    if (budgetMs > 0) {
        for (auto &[id, entry] : d->entries) {
            if (entry.hasDrainableReportAppends() && !entry.reportAppendInFlight) {
                d->dispatchNextReportAppend(id);
            }
        }
    } else if (std::ranges::any_of(d->entries, [](const auto &kv) {
                   return !kv.second.pendingReportAppends.empty();
               })) {
        d->shutdownStorageClean = false;
    }

    if (hasPermittedDrain) {
        d->shutdownDraining = true;
        d->shutdownDrainUntil = d->monotonicNow() + std::min<std::int64_t>(budgetMs / 2, 500);
        for (auto &[id, entry] : d->entries) {
            if (entry.enabled && entry.process && entry.process->ready()
                && containsStr(entry.manifest.status.granted, "playback.report")
                && (Impl::reportWork(entry) || !entry.delivered.empty())) {
                d->deliver(id);
            }
        }
    } else {
        d->beginShutdownStop();
    }
    d->shutdownTimer.start(25);
    if (drainCorrelations) {
        drainCorrelations([this, alive = d->alive.token()](bool ok) {
            if (!alive.alive()) return;
            d->correlationsDrained = true;
            d->shutdownStorageClean &= ok;
            d->checkShutdown();
        });
    }
    d->shutdownStarting = false;
    d->checkShutdown();
}
bool ExtensionHost::maintenanceTimerActiveForTest() const
{
    return d && d->maintenance.isActive();
}
ExtensionProcess *ExtensionHost::processForTest(const std::string &id) const
{
    if (!d) return nullptr;
    if (id.empty()) {
        for (const auto &[key, entry] : d->entries) {
            if (entry.process) return entry.process.get();
        }
        return nullptr;
    }
    const auto *entry = d->find(id);
    return entry ? entry->process.get() : nullptr;
}

void ExtensionHost::manageReports(const Json &args, std::function<void(Json)> done)
{
    const auto id = muzaiten::native::getString(args, "id");
    const auto target = muzaiten::native::getString(args, "target");
    const auto verb = muzaiten::native::getString(args, "action");
    const auto invalid = std::string("Reports changed or are unavailable. Review the reports again.");
    auto *entry = d->find(id);
    if (!entry || target.empty() || !isStorageHealthy() || d->shuttingDown || entry->managingReports
        || entry->opening || entry->removing || entry->updating || entry->totalPendingWrites())
        return done(failure(invalid));
    const auto match = std::ranges::find_if(entry->reports, [&](const auto &group) {
        return target == Impl::reportTarget(*entry, group);
    });
    if (match == entry->reports.end()) return done(failure(invalid));
    ExtensionReportAction action;
    if (verb == "discard" && args.is_object() && args.size() == 4 && muzaiten::native::getBool(args, "confirmed", false)) {
        action = ExtensionReportAction::Discard;
    } else if (verb == "hide" && args.is_object() && args.size() == 3 && match->visible) {
        action = ExtensionReportAction::Hide;
    } else if (verb == "retry" && args.is_object() && args.size() == 3 && Impl::canRetryReport(*entry, *match)
               && d->eligible(*entry)) {
        action = ExtensionReportAction::ValidateRetry;
    } else {
        return done(failure(std::string("Select an available report action and confirm any discard.")));
    }
    const auto *row = Impl::currentConnection(*entry);
    const auto ref = row ? row->status.ref : ExtensionConnectionRef{};
    entry->managingReports = true;
    d->outbox.manageReports(*match, ref, entry->connections.size(), action,
        [this, done = std::move(done), id, target, action, group = *match, invalid](bool ok, std::string problem) {
            auto *current = d->find(id);
            if (current) current->managingReports = false;
            d->refresh();
            if (!ok) return done(failure(problem));
            if (action == ExtensionReportAction::ValidateRetry) {
                if (!current || d->shuttingDown || current->opening || current->removing
                    || target != Impl::reportTarget(*current, group) || !Impl::canRetryReport(*current, group)
                    || !d->start(*current)) return done(failure(invalid));
                Impl::retireReportGroup(*current, group, true);
                d->deliver(id);
            } else if (action == ExtensionReportAction::Discard && current) {
                Impl::retireReportGroup(*current, group, false);
            }
            done(Json{{"ok", true}, {"accepted", true},
                      {"count", action == ExtensionReportAction::Hide ? group.visible : group.count}});
        });
}

bool ExtensionHost::Impl::hasForegroundMediaResolve(const std::string &extensionId) const
{
    const auto it = entries.find(extensionId);
    return it != entries.end() && !it->second.foregroundMediaResolves.empty();
}

void ExtensionHost::Impl::beginForegroundMediaResolve(Entry &entry, Async::RequestId requestId)
{
    const bool wasActive = !entry.foregroundMediaResolves.empty();
    entry.foregroundMediaResolves.insert(requestId);
    if (!wasActive && !entry.foregroundMediaResolves.empty()) {
        q->foregroundMediaResolveChanged(entry.manifest.status.id, true);
    }
}

void ExtensionHost::Impl::endForegroundMediaResolve(Entry &entry, Async::RequestId requestId)
{
    if (!entry.foregroundMediaResolves.erase(requestId)) return;
    if (!entry.foregroundMediaResolves.empty()) return;
    const std::string extId = entry.manifest.status.id;
    q->foregroundMediaResolveChanged(extId, false);
    if (shuttingDown) {
        entry.foregroundResolveIdleWakes.clear();
        return;
    }
    post([this, extId] { resumePausedArtworkForExtension(extId); });
    auto wakes = std::exchange(entry.foregroundResolveIdleWakes, {});
    for (auto &wake : wakes) {
        if (wake.alive.alive() && wake.callback) {
            post([alive = std::move(wake.alive), cb = std::move(wake.callback)]() mutable {
                if (alive.alive() && cb) cb();
            });
        }
    }
}

void ExtensionHost::Impl::clearForegroundMediaResolves(Entry &entry)
{
    if (entry.foregroundMediaResolves.empty()) return;
    entry.foregroundMediaResolves.clear();
    const std::string extId = entry.manifest.status.id;
    q->foregroundMediaResolveChanged(extId, false);
    if (shuttingDown) {
        entry.foregroundResolveIdleWakes.clear();
        return;
    }
    post([this, extId] { resumePausedArtworkForExtension(extId); });
    auto wakes = std::exchange(entry.foregroundResolveIdleWakes, {});
    for (auto &wake : wakes) {
        if (wake.alive.alive() && wake.callback) {
            post([alive = std::move(wake.alive), cb = std::move(wake.callback)]() mutable {
                if (alive.alive() && cb) cb();
            });
        }
    }
}

void ExtensionHost::Impl::registerForegroundResolveIdleWake(const std::string &extensionId, const void *tag,
                                                          muzaiten::native::AliveToken wakeAlive,
                                                          std::function<void()> callback)
{
    if (!wakeAlive.alive() || !callback || shuttingDown) return;
    auto *entry = find(extensionId);
    if (!entry || entry->foregroundMediaResolves.empty()) {
        post([wakeAlive = std::move(wakeAlive), cb = std::move(callback)]() mutable {
            if (wakeAlive.alive() && cb) cb();
        });
        return;
    }
    auto &wakes = entry->foregroundResolveIdleWakes;
    std::erase_if(wakes, [](const Entry::ForegroundResolveIdleWake &w) { return !w.alive.alive(); });
    for (auto &existing : wakes) {
        if (existing.tag == tag) {
            existing.alive = std::move(wakeAlive);
            existing.callback = std::move(callback);
            return;
        }
    }
    wakes.push_back(Entry::ForegroundResolveIdleWake{tag, std::move(wakeAlive), std::move(callback)});
}

bool ExtensionHost::hasForegroundMediaResolve(const std::string &extensionId) const
{
    return d->hasForegroundMediaResolve(extensionId);
}

void ExtensionHost::registerForegroundResolveIdleWake(const std::string &extensionId, const void *tag,
                                                      muzaiten::native::AliveToken alive,
                                                      std::function<void()> callback)
{
    d->registerForegroundResolveIdleWake(extensionId, tag, std::move(alive), std::move(callback));
}

Json ExtensionHost::handleIpc(const std::string &command, const Json &args)
{
    if (command == std::string("extensions-log")) {
        const std::string id = muzaiten::native::getString(args, "id");
        const auto *entry = d->find(id);
        if (!entry) return failure(std::string("Unknown extension"));
        return muzaiten::SecretRedactor::global().redactJson(Json{
            {"ok", true},
            {"id", id},
            {"lines", muzaiten::native::toJsonStringArray(entry->diagnostics->entries())},
        });
    }
    if (command == std::string("extensions-list") || command == std::string("extensions-status")) {
        Json values = Json::array();
        const std::string id = muzaiten::native::getString(args, "id");
        for (const auto &status : extensionStatuses(id, command == std::string("extensions-status"))) {
            auto value = extensionStatusJson(status);
            if (const auto *entry = d->find(status.id)) value["report_groups"] = Impl::reportGroups(*entry);
            values.push_back(std::move(value));
        }
        return muzaiten::SecretRedactor::global().redactJson(Json{
            {"ok", true},
            {"extensions", std::move(values)},
            {"secret_storage", secretStatus().toJson()},
            {"online_checks", onlineReleaseChecks()},
            {"storage_ready", d->initialized && d->backlogsLoaded},
            {"storage_error", d->storageError},
        });
    }
    const std::string id = muzaiten::native::getString(args, "id");
    if (command == std::string("extensions-enable") || command == std::string("extensions-disable")) {
        const bool enable = command == std::string("extensions-enable");
        std::vector<std::string> grants;
        if (const Json *value = muzaiten::native::findField(args, "grants")) {
            if (!enable || !value->is_array() || value->size() > 64)
                return failure(std::string("Extension grants must be a list of optional capabilities"));
            for (const auto &grant : *value) {
                if (!grant.is_string() || grant.get_ref<const std::string &>().empty())
                    return failure(std::string("Invalid optional extension capability"));
                grants.push_back(grant.get<std::string>());
            }
        }
        if (!setEnabled(id, enable, muzaiten::native::getBool(args, "acknowledge_backlog", false), grants))
            return failure(lastError());
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == std::string("extensions-connect")) {
        auto *entry = d->find(id);
        if (!entry || !d->backlogsLoaded || entry->removing || !containsStr(entry->manifest.status.granted, "connections"))
            return failure(std::string("Extension connections are unavailable or need approval"));
        if (!d->eligible(*entry)) return failure(std::string("Extension is unavailable or needs approval"));
        if (entry->process && entry->process->ready()
            && (entry->reopenRejected || (!entry->binding && !Impl::currentConnection(*entry)))) {
            // A helper that was refused after removal gets a new handshake.
            d->replaceProcess(*entry, std::string("Extension restarted for connection"));
            entry->opening.reset();
        }
        entry->allowAfterRemoval = true;
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        if (!d->start(*entry)) { entry->allowAfterRemoval = false; return failure(std::string("Extension could not start")); }
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == std::string("extensions-remove-connection")) {
        auto *entry = d->find(id);
        const auto ref = ExtensionConnectionRef::read(args);
        if (!entry || !ref || !d->removeConnection(*entry, *ref))
            return failure(std::string("Extension connection is stale or unavailable"));
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == std::string("extensions-invoke")) {
        const auto *entry = d->find(id);
        const std::string action = muzaiten::native::getString(args, "action");
        if (!entry || !entry->enabled || entry->blocked || !containsStr(entry->manifest.status.granted, "actions")) return failure(std::string("Extension is disabled or unavailable"));
        if (std::none_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(), [&](const auto &a) { return a.id == action; }))
            return failure(std::string("Unknown extension action"));
        if (const Json *inputVal = muzaiten::native::findField(args, "input"); inputVal && !inputVal->is_object())
            return failure(std::string("Extension input must be an object"));
        const auto request = invokeAction(id, action, muzaiten::native::getObjectOrEmpty(args, "input"), [this](auto result) {
            if (result.ok()) actionReady(std::move(*result.value));
            else notice(result.error.message, 10000);
        });
        return Json{{"ok", true}, {"accepted", true}, {"request", static_cast<std::int64_t>(request)}};
    }
    return failure(std::string("Unknown extension command"));
}
