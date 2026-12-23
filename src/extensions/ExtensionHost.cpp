#include "extensions/ExtensionHostInternal.h"

namespace muzaiten::extension_host_detail {
using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

ExtensionSecretBackend readSecretBackend(SettingsStore &settings)
{
    const auto saved = settings.setting(secretBackendSetting.toStdString());
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::SessionMemory))
        return ExtensionSecretBackend::SessionMemory;
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::Passphrase))
        return ExtensionSecretBackend::Passphrase;
    return ExtensionSecretBackend::Keyring;
}

qint64 now()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
QString approvalKey(const QString &id) { return QStringLiteral("extensions/approval/") + id; }

Approval readApproval(const QString &setting)
{
    if (setting.isEmpty()) return {};
    const auto parsed = jsonqt::parseJsonObject(setting.toUtf8());
    if (!parsed || parsed->empty()) return {setting.toLatin1(), {}, true, true, {}};
    const Json &object = *parsed;
    Approval approval{jsonqt::qstr(object, "fingerprint").toLatin1(), {},
                      jsonqt::boolField(object, "enabled", false), false,
                      jsonqt::qstr(object, "version")};
    approval.capabilities = jsonqt::qstrList(object, "approved");
    approval.requested = jsonqt::fieldObject(object, "requested");
    return approval;
}

QStringList grantFor(const ExtensionManifest &manifest, const Approval &approval)
{
    if (!manifest.valid || !approval.enabled || manifest.fingerprint.isEmpty()
        || manifest.fingerprint != approval.fingerprint) return {};
    QStringList grant = manifest.status.capabilities;
    for (const auto &capability : manifest.status.availableOptional)
        if (!approval.legacy && approval.capabilities.contains(capability)) grant.append(capability);
    return grant;
}

Json failure(const QString &error) { return Json{{"ok", false}, {"error", jsonqt::jstr(error)}}; }

QString plainText(const QString &text)
{
    QString safe = text.left(4096);
    QString out;
    qsizetype pos = 0;
    const qsizetype len = safe.size();
    while (pos < len) {
        const qsizetype sep = safe.indexOf(QLatin1StringView("://"), pos);
        if (sep < 0) {
            if (!out.isEmpty()) out.append(QStringView(safe).mid(pos));
            break;
        }
        qsizetype start = -1;
        if (sep >= 5 && QStringView(safe).sliced(sep - 5, 5).compare(QLatin1StringView("https"), Qt::CaseInsensitive) == 0) {
            start = sep - 5;
        } else if (sep >= 4 && (QStringView(safe).sliced(sep - 4, 4).compare(QLatin1StringView("http"), Qt::CaseInsensitive) == 0
                                || QStringView(safe).sliced(sep - 4, 4).compare(QLatin1StringView("file"), Qt::CaseInsensitive) == 0)) {
            start = sep - 4;
        }
        const qsizetype afterSep = sep + 3;
        if (start >= pos && afterSep < len && !safe[afterSep].isSpace()) {
            qsizetype end = afterSep;
            while (end < len && !safe[end].isSpace()) ++end;
            if (out.isEmpty()) out.reserve(len);
            out.append(QStringView(safe).mid(pos, start - pos));
            out.append(QStringLiteral("[redacted URL]"));
            pos = end;
        } else {
            if (!out.isEmpty()) out.append(QStringView(safe).mid(pos, afterSep - pos));
            pos = afterSep;
        }
    }
    return QString::fromStdString(
        muzaiten::SecretRedactor::global().redactString((out.isEmpty() ? safe : out).toStdString()));
}

} // namespace muzaiten::extension_host_detail

namespace {
using namespace Qt::StringLiterals;
using muzaiten::extension_host_detail::Approval;
using muzaiten::extension_host_detail::approvalKey;
using muzaiten::extension_host_detail::failure;
using muzaiten::extension_host_detail::grantFor;
using muzaiten::extension_host_detail::maxConcurrentSignIns;
using muzaiten::extension_host_detail::now;
using muzaiten::extension_host_detail::plainText;
using muzaiten::extension_host_detail::readApproval;
using muzaiten::extension_host_detail::readSecretBackend;
using muzaiten::extension_host_detail::secretBackendSetting;

std::optional<ExtensionSecrets::Operation> secretMethod(const QString &method)
{
    using Operation = ExtensionSecrets::Operation;
    if (method == QStringLiteral("secrets.get")) return Operation::Get;
    if (method == QStringLiteral("secrets.put")) return Operation::Put;
    if (method == QStringLiteral("secrets.delete")) return Operation::Delete;
    return {};
}
std::optional<QString> secretText(std::string_view sv)
{
    auto utf16 = muzaiten::native::utf8ToUtf16Strict(sv);
    if (!utf16) return {};
    return QString(reinterpret_cast<const QChar *>(utf16->data()), static_cast<qsizetype>(utf16->size()));
}

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

void copyField(Json &dst, std::string_view dstKey, const Json &src, std::string_view srcKey)
{
    if (const Json *val = jsonqt::findField(src, srcKey)) {
        dst[std::string(dstKey)] = *val;
    } else {
        dst.erase(std::string(dstKey));
    }
}

Json releaseRecordFor(const ExtensionReleaseStore &store, const QString &id)
{
    return jsonqt::fieldObject(store.records(), jsonqt::jstr(id));
}

Json requestedCapabilities(const ExtensionStatus &status)
{
    auto required = status.capabilities;
    auto optional = status.optionalCapabilities;
    required.sort();
    optional.sort();
    return Json{{"required", jsonqt::toJsonStringArray(required)},
                {"optional", jsonqt::toJsonStringArray(optional)}};
}
bool saveApproval(SettingsStore &settings, const QString &id, const Approval &approval)
{
    Json value = {{"fingerprint", jsonqt::jstr(approval.fingerprint)},
                  {"approved", jsonqt::toJsonStringArray(approval.capabilities)},
                  {"enabled", approval.enabled}};
    if (!approval.requested.empty()) value["requested"] = approval.requested;
    if (!approval.version.isEmpty()) value["version"] = jsonqt::jstr(approval.version);
    return settings.setSetting(approvalKey(id).toStdString(), muzaiten::native::dumpJson(value));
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
    if (value.is_string()) return !jsonqt::qstrVal(value).contains(QStringLiteral("://"), Qt::CaseInsensitive);
    if (value.is_array()) {
        for (const auto &item : value) if (!validReportContextValue(item, depth + 1)) return false;
        return true;
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            const auto lower = QString::fromStdString(it.key()).toLower();
            if (lower == QStringLiteral("url") || lower == QStringLiteral("uri")
                || lower == QStringLiteral("token") || lower == QStringLiteral("access_token")
                || lower == QStringLiteral("refresh_token") || lower == QStringLiteral("authorization")
                || lower == QStringLiteral("credentials") || lower == QStringLiteral("password")
                || lower == QStringLiteral("secret"))
                return false;
            if (!validReportContextValue(it.value(), depth + 1)) return false;
        }
        return true;
    }
    return true;
}
QString sanitizeReportErrorCode(const QString &raw)
{
    static const QSet<QString> allowed{
        QStringLiteral("playback_failed"), QStringLiteral("resolve_failed"),
        QStringLiteral("stream_stalled"), QStringLiteral("stream_start_timeout"),
        QStringLiteral("rendition_unavailable"), QStringLiteral("lease_unavailable"),
        QStringLiteral("source_unavailable"), QStringLiteral("storage_unavailable"),
        QStringLiteral("extension_disabled"), QStringLiteral("extension_unavailable"),
        QStringLiteral("stale_connection"),
    };
    return allowed.contains(raw) ? raw : QStringLiteral("playback_failed");
}
QString normalizeLeaseInvalidationReason(const QString &raw)
{
    static const QSet<QString> allowed{
        QStringLiteral("signed_out"), QStringLiteral("connection_removed"),
        QStringLiteral("connection_replaced"), QStringLiteral("quality_changed"),
        QStringLiteral("extension_disabled"), QStringLiteral("revoked"),
        QStringLiteral("expired"), QStringLiteral("lease_invalidated"),
    };
    return allowed.contains(raw) ? raw : QStringLiteral("lease_invalidated");
}
QString deferredSelfCheckReasonText(const QString &reason)
{
    if (reason == u"http_timeout"_s)
        return u"Deferred: network timeout during activation self-check"_s;
    if (reason == u"upstream_unavailable"_s || reason == u"player_js_missing"_s)
        return u"Deferred: upstream unavailable during activation self-check"_s;
    return u"Deferred: offline during activation self-check"_s;
}
QString joinFsPath(const QString &base, const QString &leaf)
{
    return QString::fromStdString((std::filesystem::path(base.toStdString()) / leaf.toStdString()).string());
}

QString absoluteParentDir(const QString &path)
{
    std::error_code ec;
    const auto abs = std::filesystem::absolute(std::filesystem::path(path.toStdString()), ec);
    const auto parent = (ec ? std::filesystem::path(path.toStdString()) : abs).parent_path();
    return QString::fromStdString(parent.string());
}

bool fsPathExists(const QString &path)
{
    if (path.isEmpty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(path.toStdString()), ec) && !ec;
}

bool isValidServiceToken(QStringView s) noexcept
{
    const auto isLowerAlnum = [](char16_t u) noexcept {
        return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
    };
    if (s.isEmpty() || !isLowerAlnum(s[0].unicode())) return false;
    bool prevSep = false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (u == u'.' || u == u'-') {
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

bool isValidExtensionIdToken(QStringView s) noexcept
{
    const auto isLowerAlnum = [](char16_t u) noexcept {
        return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
    };
    if (s.isEmpty() || s.size() > 64 || !isLowerAlnum(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnum(u) && u != u'.' && u != u'-') return false;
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
using namespace Qt::StringLiterals;

ExtensionHost::Impl::Impl(ExtensionHost *owner, Paths p, SettingsStore &store, Timing limits,
                          muzaiten::native::EventLoop *eventLoop)
    : q(owner), loop(eventLoop != nullptr ? eventLoop : &muzaiten::native::EventLoop::requireCurrent()),
      ownerThread(std::this_thread::get_id()),
      paths(std::move(p)), releases(paths.managedRoot), releaseTimer(*loop), autoDispatch(*loop),
      timing(limits), settings(store), outbox(paths.outboxPath, loop),
      secrets({paths.profileRoot.toStdString(), paths.configRoot.toStdString(),
               absoluteParentDir(paths.outboxPath).toStdString(), paths.dataRoot.toStdString()},
              absoluteParentDir(paths.outboxPath).toStdString(), readSecretBackend(settings)),
      mediaResolver(ExtensionMediaHooks{
          .request = [this](QString id, QString method, Json params, auto done, quint64 attempt) {
              return request(id, method, params, std::move(done), attempt);
          },
          .serviceRouting = [this]() {
              return q->serviceRouting();
          },
          .routeTrack = [this](const Track &track, ServiceRoutingTable::TrackUse use) {
              return q->serviceRouting()->routeTrack(track, use);
          },
          .playbackWaitReason = [this](const Track &track, const ServiceRouteResult &route) {
              return QString::fromStdString(q->serviceRouting()->playbackWaitReason(track, route));
          },
          .routedConnection = [this](const ServiceRouteResult &route) {
              return QString::fromStdString(q->serviceRouting()->artworkConnection(route));
          },
          .sharedExtensionDisplay = [this](const Track &track) {
              return q->sharedExtensionDisplay(track);
          },
          .cancel = [this](auto id) { cancel(id); },
          .hasLeaseGrant = [this](const QString &id) {
              const auto *entry = find(id);
              return entry && entry->enabled && entry->manifest.status.granted.contains(QStringLiteral("lease"));
          },
          .requiresConnection = [this](const QString &id) {
              return q->extensionUsesConnections(id);
          },
          .hasConnection = [this](const QString &id) {
              const auto *entry = find(id);
              if (!entry) return false;
              if (entry->binding) return true;
              const auto *row = currentConnection(*entry);
              return row && row->fingerprint == entry->manifest.fingerprint;
          },
          .activeConnection = [this](const QString &id) -> std::optional<ExtensionConnectionRef> {
              const auto *entry = find(id);
              return entry && entry->binding ? entry->binding : std::nullopt;
          },
          .processGeneration = [this](const QString &id) -> quint64 {
              const auto *entry = find(id);
              return entry ? entry->generation : 0;
          },
          .prefetchLimits = [this](const QString &id) -> MediaResolver::PrefetchLimits {
              const auto *entry = find(id);
              if (!entry || !entry->manifest.negotiatedFeatures.contains(ExtensionProtocol::prefetch)) return {0, 0};
              const auto &cap = entry->manifest.status.streamingCapacity;
              return {cap.maxPrefetchDepth, cap.minSpeculativeResolveIntervalMs};
          },
          .canAdmitPlayback = [this](const QString &id, QString *errorOut) {
              return canAdmitReportablePlayback(id, errorOut);
          },
          .requiresPlaybackAdmission = [this](const Track &track) {
              const auto route = q->serviceRouting()->routeTrack(track);
              return reportable(find(QString::fromStdString(route.extensionId)));
          },
          .admitPlayback = [this](const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done) {
              appendReport(event, std::move(done));
          },
          .sourceIsCurrent = [this](const PlayableSource &source) {
              const auto *entry = find(QString::fromStdString(source.extensionId));
              if (!entry || !live(*entry, source.processGeneration) || entry->opening || entry->removing) return false;
              const auto scope = source.connectionId.empty() ? std::nullopt
                  : std::optional{ExtensionConnectionRef{QString::fromStdString(source.connectionId), source.connectionGeneration}};
              if (entry->binding != scope) return false;
              if (!source.lease.valid()) return true;
              const auto held = entry->leases.constFind(QString::fromStdString(source.lease.leaseId));
              return held != entry->leases.cend() && held->occurrenceId == source.lease.occurrenceId;
          },
          .registerLease = [this](const MediaLease &lease) { return registerLease(lease); },
          .promoteSource = [this](const PlayableSource &source) {
              auto *entry = find(QString::fromStdString(source.extensionId));
              if (!entry || !live(*entry, source.processGeneration)) return false;
              const auto &lease = source.lease;
              const QString leaseIdQ = QString::fromStdString(lease.leaseId);
              if (lease.valid()) {
                  auto held = entry->leases.find(leaseIdQ);
                  if (held == entry->leases.end() || held->occurrenceId != lease.occurrenceId
                      || held->connectionId != lease.connectionId || held->connectionGeneration != lease.connectionGeneration)
                      return false;
                  held->speculative = false;
              }
              const QString connIdQ = QString::fromStdString(source.connectionId);
              const QString occIdQ = QString::fromStdString(source.queueOccurrenceId);
              for (auto &read : entry->readReservations) {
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
          .endRead = [this](const QString &id, quint64 reservation) { endRead(id, reservation); },
          .allowedLocalRoots = [this](const QString &id) -> QStringList {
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
    const QString hostStateDir = !paths.outboxPath.isEmpty()
        ? absoluteParentDir(paths.outboxPath)
        : absoluteParentDir(paths.stateRoot);
    settingsRoot = joinFsPath(hostStateDir, QStringLiteral("extension-settings"));
    for (auto manifest : ExtensionManifestReader::discover(paths.manifestDirs + releases.directories())) {
        Entry entry;
        entry.manifest = std::move(manifest);
        auto &status = entry.manifest.status;
        entry.approval = readApproval(QString::fromStdString(settings.setting(approvalKey(status.id).toStdString())));
        if (entry.manifest.valid && !entry.approval.fingerprint.isEmpty())
            approvedPaths.insert(status.id, entry.manifest.path);
        entries.emplace(status.id, std::move(entry));
    }
    releaseTimer.setSingleShot(true);
    releaseTimer.onTimeout([this] {
        if (shuttingDown || !q->onlineReleaseChecks()) return;
        releaseTimer.start((23 * 60 + randomBoundedInt(121)) * 60000);
        q->releaseCommand(u"check"_s, {}, [](const auto &) {});
    });
    autoDispatch.setSingleShot(true);
    autoDispatch.onTimeout([this] { dispatchAutoUpdate(); });
    checkingFingerprints = !approvedPaths.isEmpty();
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
            for (const auto &route : catalogueRoutes.keys()) advanceCatalogueRoute(route);
            if (!releases.records().empty() && q->onlineReleaseChecks()) {
                for (const auto &[id, entry] : entries) {
                    if (!q->needsCompatibilityReleaseCheck(id, true) || !autoEnabled(id)) incompatibleChecked.remove(id);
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

bool ExtensionHost::Impl::autoEnabled(const QString &id) const
{
    return settings.setting("extensions/auto-update/" + id.toStdString()) == "1";
}

bool ExtensionHost::Impl::mediaBusy(const Entry &entry) const
{
    return !entry.mediaResolves.isEmpty() || !entry.leases.isEmpty() || !entry.readReservations.isEmpty()
        || (player != nullptr && playerAlive && player->usesExtensionForPlayback(entry.manifest.status.id.toStdString()));
}

void ExtensionHost::Impl::scheduleAutoUpdate()
{
    if (!releaseBusy && (!pendingChecks.isEmpty() || !pendingUpdates.isEmpty()) && !autoDispatch.isActive())
        autoDispatch.start(0);
}

void ExtensionHost::Impl::dispatchAutoUpdate()
{
    if (releaseBusy || shuttingDown || !q->onlineReleaseChecks() || !initialized || !backlogsLoaded) return;
    QString id, operation;
    if (!pendingChecks.isEmpty()) {
        id = *pendingChecks.begin();
        pendingChecks.remove(id);
        operation = u"check"_s;
    } else {
        for (const auto &candidate : std::as_const(pendingUpdates)) {
            auto *entry = find(candidate);
            if (entry && !mediaBusy(*entry) && !entry->opening && !entry->updating && !entry->removing) {
                id = candidate;
                break;
            }
        }
        if (id.isEmpty()) return;
        pendingUpdates.remove(id);
        operation = u"automatic"_s;
    }
    if (!autoEnabled(id)) return scheduleAutoUpdate();
    q->releaseCommand(operation, Json{{"id", jsonqt::jstr(id)}}, [this](const auto &) { scheduleAutoUpdate(); });
}

bool ExtensionHost::Impl::hasLocalManifestOnDisk(const QString &id) const
{
    if (const auto it = entries.find(id); it != entries.end()) {
        const auto record = releaseRecordFor(releases, id);
        const bool managed = !record.empty() && it->second.manifest.path == releases.manifest(id, record);
        if (!managed && fsPathExists(it->second.manifest.path))
            return true;
    }
    for (const auto &directory : paths.manifestDirs) {
        if (directory.isEmpty()) continue;
        std::error_code ec;
        const std::filesystem::path dirFs(directory.toStdString());
        if (!std::filesystem::is_directory(dirFs, ec) || ec) continue;
        if (std::filesystem::exists(dirFs / (id.toStdString() + ".extension.json"), ec) && !ec) return true;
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
            if (parsed && parsed->is_object() && jsonqt::qstr(*parsed, "id") == id) return true;
        }
    }
    return false;
}

void ExtensionHost::Impl::resolveLaunchCompletion(const QString &id, bool ok, const QString &code)
{
    if (auto cb = pendingLaunchCompletions.take(id)) cb(ok, code);
}

void ExtensionHost::Impl::finishLaunch(const QString &id)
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
        q->notice(u"Could not confirm the updated extension"_s, 12000);
        if (releaseRecordFor(releases, id) != record) {
            if (auto *e = find(id)) e->checkingLaunch = false;
            resolveLaunchCompletion(id, false, u"confirmation_failed"_s);
            return;
        }
    }
    if (auto *e = find(id)) e->checkingLaunch = false;
    q->extensionsChanged();
    resolveLaunchCompletion(id, true, {});
}

void ExtensionHost::Impl::checkLaunch(const QString &id, const muzaiten::native::Deadline &deadline)
{
    auto *entry = find(id);
    if (!entry) {
        resolveLaunchCompletion(id, false, u"launch_failed"_s);
        return;
    }
    if (deadline.hasExpired()) return rollbackRelease(id, u"handshake_timeout"_s);
    entry->checkingLaunch = true;
    const auto directory = jsonqt::fieldValue(releaseRecordFor(releases, id), "directory");
    const auto remaining = std::max<qint64>(0, deadline.remainingTimeMs());
    postAfter(std::chrono::milliseconds(remaining), [this, id, directory] {
        auto *current = find(id);
        if (!shuttingDown && current && current->checkingLaunch
            && jsonqt::fieldValue(releaseRecordFor(releases, id), "directory") == directory)
            rollbackRelease(id, u"handshake_timeout"_s);
    });
    const auto *row = currentConnection(*entry);
    if (!start(*entry, row ? std::optional(row->status.ref) : std::nullopt)) {
        rollbackRelease(id, entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate
            ? u"compatibility_failed"_s : u"launch_failed"_s);
    } else if (entry->process && entry->process->ready()) {
        finishLaunch(id);
    } else {
        tick();
        scheduleWakes();
    }
}

void ExtensionHost::Impl::rollbackRelease(const QString &id, const QString &code)
{
    auto *entry = find(id);
    auto record = releaseRecordFor(releases, id);
    const auto probation = jsonqt::fieldObject(record, "probation");
    if (!entry || (probation.empty() && !record.contains("restore_approval"))) {
        resolveLaunchCompletion(id, false, code);
        return;
    }
    entry->checkingLaunch = false;
    entry->updating = true;
    entry->enabled = false;
    invalidateSecretBinding(*entry);
    invalidateCatalogue(*entry, u"extension_unavailable"_s);
    clearCheckedProvenance(*entry);
    invalidateSignIn(*entry);
    replaceProcess(*entry, u"Restoring the previous extension release"_s);
    clearBinding(*entry);
    const bool adoptRollback = jsonqt::boolField(probation, "adopt_local", false)
        || jsonqt::boolField(record, "restore_adopt_local", false);
    if (!probation.empty()) {
        if (adoptRollback) {
            copyField(record, "failed_version", record, "version");
            record["rollback_reason"] = jsonqt::jstr(code);
            copyField(record, "restore_approval", probation, "approval");
            copyField(record, "restore_from", record, "approved_files");
            record["restore_adopt_local"] = true;
            record.erase("probation");
            record.erase("auto_reason");
            record.erase("review_digest");
            record.erase("migrate_from");
            if (!releases.save(id, record)) {
                q->notice(u"Could not record failed extension adoption"_s, 12000);
                if (releaseRecordFor(releases, id) != record) {
                    entry->updating = false;
                    resolveLaunchCompletion(id, false, code);
                    return;
                }
            }
        } else {
            auto previous = jsonqt::fieldObject(probation, "record");
            copyField(previous, "previous", record, "directory");
            copyField(previous, "previous_digest", record, "installed_digest");
            copyField(previous, "highest", record, "highest");
            copyField(previous, "highest_digest", record, "highest_digest");
            copyField(previous, "failed_version", record, "version");
            previous["rollback_reason"] = jsonqt::jstr(code);
            copyField(previous, "restore_approval", probation, "approval");
            copyField(previous, "restore_from", record, "approved_files");
            previous.erase("auto_reason");
            previous.erase("review_digest");
            previous.erase("migrate_from");
            if (!releases.save(id, previous)) {
                q->notice(u"Could not reactivate the previous extension release"_s, 12000);
                if (releaseRecordFor(releases, id) != previous) {
                    entry->updating = false;
                    resolveLaunchCompletion(id, false, code);
                    return;
                }
            }
            record = std::move(previous);
        }
    }
    const auto saved = jsonqt::qstr(record, "restore_approval");
    const auto approval = readApproval(saved);
    if (!adoptRollback) {
        auto previous = ExtensionManifestReader::read(releases.manifest(id, record));
        const bool incompatible = previous.status.state == ExtensionStatus::State::NeedsUpdate;
        const bool previousFilesOk = incompatible || releases.verifyManagedFiles(id, record);
        if ((!incompatible && (!previous.valid || previous.fingerprint != approval.fingerprint || !previousFilesOk))
            || approval.fingerprint != jsonqt::qstr(record, "approved_files").toLatin1()) {
            entry->updating = false;
            q->notice(u"Previous extension files do not match their approval"_s, 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        previous.status.outboxBacklog = entry->manifest.status.outboxBacklog;
        previous.status.oldestUnackedMs = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(previous);
    }
    auto restored = [this, id, saved, approval, record, adoptRollback, code](QString problem) mutable {
        auto *e = find(id);
        if (!e || !problem.isEmpty() || !settings.setSetting(approvalKey(id).toStdString(), saved.toStdString())) {
            if (e) e->updating = false;
            q->notice(u"Could not restore the extension connection approval"_s, 12000);
            resolveLaunchCompletion(id, false, code);
            return;
        }
        e->approval = approval;
        if (adoptRollback) {
            e->enabled = false;
            e->manifest.status.granted.clear();
            e->manifest.status.state = ExtensionStatus::State::NeedsApproval;
            e->manifest.status.message = u"Managed adoption rolled back ("_s + code + u")"_s;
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
            q->notice(u"Could not confirm extension rollback"_s, 12000);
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
    if (row->fingerprint != jsonqt::qstr(record, "restore_from").toLatin1()) {
        entry->updating = false;
        q->notice(u"Saved connection does not match the failed release"_s, 12000);
        resolveLaunchCompletion(id, false, code);
        return;
    }
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    op.extension = id;
    op.fingerprint = row->fingerprint;
    op.newFingerprint = approval.fingerprint;
    op.ref = row->status.ref;
    outbox.connections(std::move(op), [this, id, restored](auto rows, QString problem) mutable {
        if (problem.isEmpty()) {
            if (auto *e = find(id)) e->connections = std::move(rows);
        }
        restored(problem);
    });
}

void ExtensionHost::Impl::resumeReleaseApprovals()
{
    // Activation records the exact old approval before account migration. A crash can
    // leave either side committed; the migrating update accepts either connection fingerprint.
    for (const auto &[id, entry] : entries) {
        const auto record = releaseRecordFor(releases, id);
        if (record.contains("probation") || record.contains("restore_approval")) {
            rollbackRelease(id, u"launch_interrupted"_s);
            continue;
        }
        const auto previous = jsonqt::qstr(record, "migrate_from").toLatin1();
        if (previous.isEmpty() || !entry.approval.enabled || previous != entry.approval.fingerprint
            || !entry.manifest.valid || entry.manifest.fingerprint != jsonqt::qstr(record, "approved_files").toLatin1()
            || entry.manifest.path != releases.manifest(id, record)) continue;
        q->approveUpdate(id, {}, [this](bool ok, const QString &reason) {
            if (!ok) q->notice(reason, 12000);
        });
    }
}

void ExtensionHost::Impl::startReportStorage()
{
    if (std::exchange(reportStorageStarted, true)) return;
    outbox.initialize([this](bool ok, QString problem) {
        initialized = ok;
        if (!ok) {
            failStartupStorage(problem);
        } else loadConnections();
    });
}

void ExtensionHost::Impl::loadConnections()
{
    if (!initialized || checkingFingerprints || shuttingDown) return;
    outbox.connections({}, [this](QVector<ExtensionStoredConnection> rows, QString code) {
        if (!code.isEmpty()) {
            initialized = false;
            failStartupStorage(QStringLiteral("Extension connection storage could not be opened"));
            return;
        }
        storageHealthy = true;
        for (auto &row : rows) getOrRecordMissing(row.extension).connections.append(std::move(row));
        QMap<QString, QString> connectedPaths;
        for (const auto &[id, entry] : entries) {
            const auto *conn = currentConnection(entry);
            if (entry.manifest.valid && entry.manifest.fingerprint.isEmpty()
                && conn && !conn->fingerprint.isEmpty() && !entry.manifest.path.isEmpty()) {
                connectedPaths.insert(id, entry.manifest.path);
            }
        }
        if (!connectedPaths.isEmpty()) {
            ++approvalRunning;
            using Results = QMap<QString, ExtensionManifest>;
            muzaiten::native::ThreadPool::global().submitTo(
                *loop,
                alive.token(),
                [pathsById = std::move(connectedPaths)] {
                    Results results;
                    for (const auto &[id, path] : pathsById.asKeyValueRange())
                        results.insert(id, ExtensionManifestReader::read(path));
                    return results;
                },
                [this](Results results) {
                    --approvalRunning;
                    if (shuttingDown) {
                        checkShutdown();
                        return;
                    }
                    for (auto [id, manifest] : results.asKeyValueRange()) {
                        auto *entry = find(id);
                        if (!entry || manifest.status.id != id) continue;
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        entry->manifest.status.granted = grantFor(entry->manifest, entry->approval);
                        const auto *conn = currentConnection(*entry);
                        if (entry->manifest.valid && !entry->manifest.fingerprint.isEmpty()
                            && conn && !conn->fingerprint.isEmpty() && conn->fingerprint != entry->manifest.fingerprint) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message =
                                u"Local extension files changed since approval. Approve changes to keep your saved account."_s;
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
                    || std::ranges::any_of(entry.manifest.secretSlots, [&](const QString &name) {
                        return !row.legacySlotNames.contains(name);
                    })))
                cleanupQueue.append({id, row.status.ref, std::nullopt});
            if (row.status.retired)
                for (const auto &slot : row.credentials) cleanupQueue.append({id, row.status.ref, slot});
        }
    }
    if (cleanupQueue.isEmpty()) return;
    cleanupFailures.clear();
    cleanupRunning = true;
    post([this] { nextCredentialCleanup(); });
}

void ExtensionHost::Impl::nextCredentialCleanup()
{
    if (shuttingDown) return;
    if (cleanupQueue.isEmpty()) {
        cleanupRunning = false;
        for (auto &[id, entry] : entries) {
            if (!entry.cleanupError.isEmpty() && !cleanupFailures.contains(id)) {
                entry.cleanupError.clear();
                q->extensionsChanged();
            }
        }
        if (std::exchange(cleanupRequested, false)) scheduleCredentialCleanup();
        return;
    }
    const auto item = cleanupQueue.takeFirst();
    const auto *entry = find(item.extension);
    const auto it = std::ranges::find_if(entry->connections, [&](const auto &row) {
        return row.status.ref == item.connection;
    });
    const auto next = [this] { post([this] { nextCredentialCleanup(); }); };
    if (it == entry->connections.end() || (item.slot && (!it->status.retired || !it->credentials.contains(*item.slot)))) {
        next();
        return;
    }
    ExtensionConnectionOperation op;
    op.extension = item.extension;
    op.fingerprint = it->fingerprint;
    op.ref = it->status.ref;
    const auto failed = [this, id = item.extension](QString reason) {
        cleanupFailures.insert(id);
        find(id)->cleanupError = std::move(reason);
        credentialRetry.start();
        q->extensionsChanged();
    };
    const auto saved = [this, item, next, failed](auto rows, QString code) {
        if (code.isEmpty()) {
            find(item.extension)->connections = std::move(rows);
            if (!item.slot) cleanupRequested = true;
            q->extensionsChanged();
        } else failed(QStringLiteral("Credential cleanup could not be recorded"));
        next();
    };
    if (!item.slot) {
        op.kind = ExtensionConnectionOperation::Kind::IndexLegacyCredentials;
        op.completeLegacyIndex = entry->manifest.fingerprint == it->credentialFingerprint;
        for (const auto &name : entry->manifest.secretSlots) {
            if (it->legacySlotNames.contains(name)) continue;
            for (const auto backend : {ExtensionSecretBackend::SessionMemory, ExtensionSecretBackend::Passphrase,
                                       ExtensionSecretBackend::Keyring})
                op.credentials.append({it->credentialFingerprint, name, backend});
        }
        outbox.connections(std::move(op), saved);
        return;
    }
    const auto &slot = *item.slot;
    op.kind = ExtensionConnectionOperation::Kind::ForgetCredential;
    op.credentials.append(slot);
    secrets.discard(item.extension.toStdString(), slot.fingerprint.toStdString(), item.connection.id.toStdString(),
        slot.name.toStdString(), slot.backend,
        [this, op = std::move(op), saved, next, failed, backend = slot.backend](ExtensionSecrets::Result result, std::string_view) mutable {
            if (result == ExtensionSecrets::Result::Ok || result == ExtensionSecrets::Result::Missing)
                outbox.connections(std::move(op), saved);
            else {
                failed(QStringLiteral("Credential deletion pending in %1%2").arg(
                    QString::fromStdString(extensionSecretBackendName(backend)),
                    result == ExtensionSecrets::Result::Locked ? QStringLiteral(" (locked)") : QString{}));
                next();
            }
        });
}

void ExtensionHost::Impl::failStartupStorage(const QString &problem)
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
    if (approvedPaths.isEmpty()) return;
    StartupTiming::mark("approval_checks_scheduled");
    ++approvalRunning;
    struct ApprovalCheckInput {
        QString path;
        Json release = Json::object();
        bool checkManaged = false;
    };
    struct ApprovalCheckOutput {
        ExtensionManifest manifest;
        bool managedTampered = false;
    };
    QMap<QString, ApprovalCheckInput> inputs;
    const auto pathsById = std::exchange(approvedPaths, {});
    for (const auto &[id, path] : pathsById.asKeyValueRange()) {
        const auto release = releaseRecordFor(releases, id);
        const bool checkManaged = !release.empty()
            && path == releases.manifest(id, release)
            && !release.contains("probation") && !release.contains("restore_approval");
        inputs.insert(id, ApprovalCheckInput{path, release, checkManaged});
    }
    using Results = QMap<QString, ApprovalCheckOutput>;
    muzaiten::native::ThreadPool::global().submitTo(
        *loop,
        alive.token(),
        [inputs = std::move(inputs), managedRoot = paths.managedRoot] {
            Results results;
            for (const auto &[id, input] : inputs.asKeyValueRange()) {
                auto manifest = ExtensionManifestReader::read(input.path);
                const bool tampered = manifest.valid && input.checkManaged
                    && !ExtensionReleaseStore::verifyManagedFilesInRoot(managedRoot, id, input.release);
                results.insert(id, ApprovalCheckOutput{std::move(manifest), tampered});
            }
            return results;
        },
        [this](Results results) {
            --approvalRunning;
            if (shuttingDown) {
                checkShutdown();
                return;
            }
            for (auto [id, output] : results.asKeyValueRange()) {
                auto &entry = entries.at(id);
                auto &manifest = output.manifest;
                if (manifest.status.id != id) {
                    entry.manifest.valid = false;
                    entry.manifest.status.state = ExtensionStatus::State::Refused;
                    entry.manifest.status.lastError = entry.manifest.status.message =
                        QStringLiteral("Extension identifier changed during discovery");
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
                    status.message = u"Managed files changed. Install a verified release again."_s;
                } else if (entry.enabled) {
                    status.state = entry.approval.fingerprint == entry.manifest.fingerprint
                        ? ExtensionStatus::State::Stopped : ExtensionStatus::State::NeedsApproval;
                }
            }
            checkingFingerprints = false;
            if (!startupStorageError.isEmpty())
                return failStartupStorage(std::exchange(startupStorageError, {}));
            q->extensionsChanged();
            loadConnections();
        });
}

ExtensionHost::Impl::Entry *ExtensionHost::Impl::find(const QString &id)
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
        row.id = status.id.toStdString();
        row.name = status.name.toStdString();
        row.valid = entry.manifest.valid;
        row.enabled = entry.enabled && entry.manifest.valid && !entry.manifest.fingerprint.isEmpty()
            && entry.approval.fingerprint == entry.manifest.fingerprint;
        row.declaresMediaResolve = status.capabilities.contains(QStringLiteral("media.resolve"))
            || status.availableOptional.contains(QStringLiteral("media.resolve"));
        row.grantedMediaResolve = row.enabled && status.granted.contains(QStringLiteral("media.resolve"));
        row.declaresConnections = status.capabilities.contains(u"connections"_s)
            || status.optionalCapabilities.contains(u"connections"_s)
            || entry.approval.capabilities.contains(u"connections"_s);
        row.usesConnections = row.enabled && status.granted.contains(QStringLiteral("connections"));
        row.reportsPlayback = row.enabled && reportable(&entry);
        const auto mediaReadiness = explicitCapabilityReadiness(entry, QStringLiteral("media.resolve"));
        row.accountAuthExpired = !entry.accountErrors.isEmpty()
            || (mediaReadiness && mediaReadiness->state == ExtensionReadiness::State::NeedsSignIn);
        row.services.reserve(static_cast<std::size_t>(status.services.size()));
        for (const QString &svc : status.services) row.services.push_back(svc.toStdString());
        row.serviceItems.assign(status.serviceItems.begin(), status.serviceItems.end());
        const ExtensionStoredConnection *activeConn = nullptr;
        if (row.enabled && connectionStorage == ServiceRoutingTable::ConnectionStorage::Loaded && !entry.removing) {
            if (entry.binding && !entry.binding->id.isEmpty()) {
                row.activeConnectionId = entry.binding->id.toStdString();
                for (const auto &conn : entry.connections) {
                    if (conn.status.ref.id == entry.binding->id) {
                        activeConn = &conn;
                        break;
                    }
                }
            } else if (!entry.reopenRejected) {
                if (const auto *conn = currentConnection(entry);
                    conn && conn->fingerprint == entry.manifest.fingerprint && !conn->status.ref.id.isEmpty()) {
                    row.activeConnectionId = conn->status.ref.id.toStdString();
                    activeConn = conn;
                }
            }
        }
        for (const auto &conn : entry.connections) {
            if (!conn.status.ref.id.isEmpty() && !conn.accountHash.isEmpty()) {
                const std::string accountHex = conn.accountHash.toHex().toStdString();
                row.accountPinsByConnection.insert_or_assign(conn.status.ref.id.toStdString(), accountHex);
                if (!conn.removed) row.connectedAccountIds.push_back(accountHex);
            }
        }
        std::ranges::sort(row.connectedAccountIds);
        row.connectedAccountIds.erase(std::ranges::unique(row.connectedAccountIds).begin(),
                                      row.connectedAccountIds.end());
        if (activeConn && !activeConn->accountHash.isEmpty()) {
            row.activeAccountId = activeConn->accountHash.toHex().toStdString();
            std::vector<std::string> accountConnIds;
            for (const auto &conn : entry.connections) {
                if (!conn.status.ref.id.isEmpty() && conn.accountHash == activeConn->accountHash)
                    accountConnIds.push_back(conn.status.ref.id.toStdString());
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

ExtensionHost::Impl::Entry &ExtensionHost::Impl::getOrRecordMissing(const QString &id)
{
    if (auto *entry = find(id)) return *entry;
    Entry missing;
    missing.manifest.status.id = missing.manifest.status.name = id;
    missing.manifest.status.state = ExtensionStatus::State::Refused;
    missing.manifest.status.message = QStringLiteral("Extension is uninstalled; its local records are retained");
    return entries.emplace(id, std::move(missing)).first->second;
}

const ExtensionStoredConnection *ExtensionHost::Impl::currentConnection(const Entry &entry)
{
    for (const auto &row : entry.connections) if (!row.status.retired) return &row;
    return nullptr;
}

bool ExtensionHost::Impl::live(const Entry &entry, quint64 generation)
{
    return entry.enabled && entry.generation == generation && entry.process && entry.process->ready();
}

bool ExtensionHost::Impl::signInSlotAvailable() const
{
    return std::ranges::count_if(entries, [](const auto &pair) {
        return pair.second.signIn && pair.second.signIn->active();
    }) < maxConcurrentSignIns;
}

bool ExtensionHost::Impl::signInAvailable(const Entry &entry) const
{
    const auto &status = entry.manifest.status;
    if (!backlogsLoaded || shuttingDown || !live(entry, entry.generation) || entry.blocked || !entry.binding
        || entry.opening || entry.removing || !status.granted.contains(ExtensionSignIn::capability)) return false;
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

ExtensionAuth *ExtensionHost::Impl::ownedSignIn(const QString &id, const QString &owner)
{
    auto *entry = find(id);
    return entry && entry->signIn && entry->signIn->ownedBy(owner) ? entry->signIn.get() : nullptr;
}

void ExtensionHost::Impl::invalidateSecretBinding(Entry &entry)
{
    if (entry.secretBinding) *entry.secretBinding = false;
    entry.secretBinding.reset();
}

qint64 ExtensionHost::Impl::monotonicNow() const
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

void ExtensionHost::Impl::failPendingScoped(Entry &entry, const QString &code, const QString &message)
{
    if (entry.pendingScoped.isEmpty()) return;
    auto queued = std::exchange(entry.pendingScoped, {});
    for (auto &req : queued) {
        requests.remove(req.id);
        post([id = req.id, code = code.toStdString(), message = message.toStdString(), done = std::move(req.done)]() mutable {
            if (done) done({id, 0, Async::Status::Failed, {}, {std::move(code), std::move(message)}});
        });
    }
    syncMaintenanceTimer();
}

void ExtensionHost::Impl::failIdleMediaRequests(Entry &entry, const QString &code, const QString &message)
{
    entry.idleStopping = false;
    auto waiting = std::exchange(entry.idleMediaRequests, {});
    for (auto &req : waiting) {
        if (!requests.remove(req.id)) continue;
        post([id = req.id, code = code.toStdString(), message = message.toStdString(), done = std::move(req.done)]() mutable {
            if (done) done({id, 0, Async::Status::Failed, {}, {std::move(code), std::move(message)}});
        });
    }
}

void ExtensionHost::Impl::replaceProcess(Entry &entry, const QString &failMessage)
{
    failPendingScoped(entry, QStringLiteral("extension_unavailable"), failMessage);
    failIdleMediaRequests(entry, QStringLiteral("extension_unavailable"), failMessage);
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
}

Json ExtensionHost::Impl::effectiveSettingsFor(const Entry &entry) const
{
    if (entry.manifest.status.settings.isEmpty()) return Json::object();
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
    if (entry.pendingScoped.isEmpty() || !entry.binding || !entry.process || !entry.process->ready()) return;
    auto queued = std::exchange(entry.pendingScoped, {});
    const auto context = entry.binding->toJson();
    const qint64 scopedNowMs = monotonicNow();
    const qint64 wallNowMs = now();
    for (auto &req : queued) {
        if (req.generation != entry.generation || req.connection.id != entry.binding->id) {
            requests.remove(req.id);
            post([id = req.id, done = std::move(req.done)]() mutable {
                if (done) done({id, 0, Async::Status::Failed, {},
                                {"stale_connection", "Extension connection changed"}});
            });
            continue;
        }
        const qint64 remaining = req.deadlineMs - scopedNowMs;
        if (remaining <= 0) {
            requests.remove(req.id);
            post([id = req.id, done = std::move(req.done)]() mutable {
                if (done) done({id, 0, Async::Status::Failed, {},
                                {"timeout", "Extension connection did not open in time"}});
            });
            continue;
        }
        for (auto it = context.begin(); it != context.end(); ++it) req.params[it.key()] = it.value();
        entry.idleSince = wallNowMs;
        const auto reqId = req.id;
        const int timeoutMs = static_cast<int>(std::min<qint64>(remaining, std::numeric_limits<int>::max()));
        entry.process->request(reqId, req.method, req.params, timeoutMs,
            [this, reqId, done = std::move(req.done)](auto result) mutable {
                requests.remove(reqId);
                if (done) done(std::move(result));
            }, req.timingAttempt);
    }
    syncMaintenanceTimer();
}

bool ExtensionHost::Impl::reportable(const Entry *entry)
{
    return entry && (entry->manifest.status.capabilities.contains(u"playback.report"_s)
        || (!entry->manifest.fingerprint.isEmpty() && entry->approval.fingerprint == entry->manifest.fingerprint
            && entry->approval.capabilities.contains(u"playback.report"_s)));
}

bool ExtensionHost::Impl::canAdmitReportablePlayback(const QString &extensionId, QString *errorOut) const
{
    const auto it = entries.find(extensionId);
    if (it == entries.end() || !reportable(&it->second)) return true;
    if (!storageHealthy || !initialized || outboxClosed || shuttingDown) {
        if (errorOut) *errorOut = QStringLiteral("Extension report storage is unavailable");
        return false;
    }
    return true;
}

void ExtensionHost::Impl::appendReport(const PlaybackSessionEvent &event, MediaResolver::AdmissionDone done)
{
    const auto ref = MediaRef::fromUri(event.trackPath);
    const QString extIdQ = ref ? QString::fromStdString(ref->extensionId) : QString{};
    auto *entry = ref ? find(extIdQ) : nullptr;
    if (!reportable(entry)) {
        if (done) done(true, {});
        return;
    }
    QString problem;
    if (!initialized || outboxClosing || (done && !canAdmitReportablePlayback(extIdQ, &problem))) {
        if (done) done(false, problem.toStdString());
        return;
    }
    auto data = event.toJson();
    data["item"] = ref->item;
    data.erase("track_path");
    data.erase("media_uri");
    if (data.contains("error")) data["error"] = jsonqt::jstr(sanitizeReportErrorCode(QString::fromStdString(event.error)));
    if (muzaiten::native::dumpJson(event.reportContext).size() > 4096
        || !validReportContextValue(event.reportContext)) {
        problem = u"Extension report context is invalid or exceeds its limit"_s;
        storageFailure(problem);
        if (done) done(false, problem.toStdString());
        return;
    }
    if (!done) {
        entry->pendingReportAppends.append(Entry::PendingReportAppend{std::move(data)});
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
         done = std::move(done)](bool ok, QString appendError) mutable {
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
                    done(ok, appendError.toStdString());
                }
            }
        });
}

void ExtensionHost::Impl::dispatchNextReportAppend(const QString &id)
{
    auto *entry = find(id);
    if (!entry || !initialized || outboxClosing || outboxClosed
        || entry->reportAppendInFlight || entry->pendingReportAppends.isEmpty())
        return;
    if (shuttingDown && entry->shutdownReportAppendFailed)
        return;
    entry->reportAppendInFlight = true;
    const Json data = entry->pendingReportAppends.front().data;
    outbox.append(id, data, [this, id](bool ok, QString appendError) mutable {
        auto *current = find(id);
        if (!current) {
            if (shuttingDown) checkShutdown();
            return;
        }
        current->reportAppendInFlight = false;
        if (ok) {
            if (!current->pendingReportAppends.isEmpty())
                current->pendingReportAppends.removeFirst();
            const bool wasRetrying = current->reportAppendRetrying;
            current->reportAppendFailures = 0;
            current->nextReportAppendRetryMs = 0;
            ++current->manifest.status.outboxBacklog;
            if (current->manifest.status.oldestUnackedMs == 0)
                current->manifest.status.oldestUnackedMs = now();
            if (!current->pendingReportAppends.isEmpty()) {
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
            const qint64 baseMs = std::max<qint64>(1, timing.maintenanceMs);
            const int shift = std::min(current->reportAppendFailures - 1, 4);
            const qint64 delayMs = std::min<qint64>(baseMs << shift, std::max<qint64>(baseMs, 15000));
            current->nextReportAppendRetryMs = monotonicNow() + delayMs;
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

void ExtensionHost::Impl::recoverStorageHealth()
{
    if (!initialized || outboxClosing || outboxClosed || storageHealthy) return;
    if (shuttingDown && !shutdownDraining) return;
    if (std::ranges::any_of(entries, [](const auto &kv) { return kv.second.reportAppendRetrying; })) return;
    const QString previousError = std::exchange(storageError, {});
    if (error == previousError) error.clear();
    for (auto &[id, entry] : entries) {
        if (entry.manifest.status.lastError == previousError)
            entry.manifest.status.lastError.clear();
    }
    storageHealthy = true;
    if (!shuttingDown) {
        q->extensionsChanged();
        refresh();
        scheduleCredentialCleanup();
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
    for (auto seq : entry.delivered.keys()) entry.retiredDelivery.insert(seq);
    entry.retiredDelivery.unite(entry.acknowledgedDelivered);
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
        if (it.value() == group.connection && it.key() <= group.lastSequence) {
            entry.retiredDelivery.insert(it.key());
            if (retry) entry.lastSent = std::min(entry.lastSent, it.key() - 1);
            it = entry.delivered.erase(it);
        } else ++it;
    }
    while (entry.retiredDelivery.size() > 512)
        entry.retiredDelivery.erase(std::min_element(entry.retiredDelivery.begin(), entry.retiredDelivery.end()));
}

void ExtensionHost::Impl::clearBinding(Entry &entry, const QString &leaseReason)
{
    const bool hadBinding = entry.binding.has_value();
    const QString previousConnectionId = entry.binding ? entry.binding->id : QString{};
    invalidateCatalogue(entry, u"stale_connection"_s);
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
    if (hadBinding || !entry.leases.isEmpty()) {
        const bool extensionWide = leaseReason == QStringLiteral("extension_disabled")
            || leaseReason == QStringLiteral("extension_exited");
        invalidateLeases(entry, {}, leaseReason, extensionWide ? QString{} : previousConnectionId);
    }
}

void ExtensionHost::Impl::invalidateBinding(Entry &entry, const QString &leaseReason)
{
    const auto previous = entry.binding;
    clearBinding(entry, leaseReason);
    if (previous && entry.process) entry.process->retireConnection(*previous);
}

bool ExtensionHost::Impl::currentSecretBinding(const Entry &entry, quint64 generation, const ExtensionConnectionRef &ref) const
{
    const auto *row = currentConnection(entry);
    return !shuttingDown && live(entry, generation) && !entry.opening && !entry.removing && !entry.updating && !entry.blocked
        && entry.binding == ref && row && row->status.ref == ref && row->fingerprint == entry.approval.fingerprint
        && entry.approval.enabled && entry.approval.fingerprint == entry.manifest.fingerprint
        && entry.manifest.status.granted.contains(ExtensionSecrets::capability);
}

void ExtensionHost::Impl::recordCredentials(const ExtensionStoredConnection &row, const QStringList &names,
                       ExtensionSecretBackend backend, std::function<void(bool)> done)
{
    ExtensionConnectionOperation op;
    op.kind = ExtensionConnectionOperation::Kind::RegisterCredentials;
    op.extension = row.extension;
    op.fingerprint = row.fingerprint;
    op.ref = row.status.ref;
    for (const auto &name : names) {
        ExtensionCredentialSlot slot{row.credentialFingerprint, name, backend};
        if (!row.credentials.contains(slot)) op.credentials.append(slot);
    }
    if (op.credentials.isEmpty()) { done(true); return; }
    outbox.connections(std::move(op), [this, id = row.extension, done = std::move(done)](auto rows, QString code) {
        if (code.isEmpty()) find(id)->connections = std::move(rows);
        done(code.isEmpty());
    });
}

void ExtensionHost::Impl::requestSecret(Entry &entry, quint64 generation, ExtensionSecrets::Operation operation,
                   const Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                   ExtensionProcess::IncomingReply reply)
{
    if (!entry.manifest.status.granted.contains(ExtensionSecrets::capability)) {
        reply({}, QStringLiteral("capability_denied"));
        return;
    }
    const auto ref = ExtensionConnectionRef::read(params);
    if (!ref || !currentSecretBinding(entry, generation, *ref)) {
        reply({}, QStringLiteral("stale_connection"));
        return;
    }
    const auto slot = jsonqt::qstr(params, "slot");
    const bool put = operation == ExtensionSecrets::Operation::Put;
    if (!params.is_object() || params.size() != (put ? 4u : 3u) || !entry.manifest.secretSlots.contains(slot)) {
        reply({}, QStringLiteral("invalid_secret_request"));
        return;
    }
    if (!entry.secretBinding) entry.secretBinding = std::make_shared<std::atomic_bool>(true);
    const auto permit = entry.secretBinding;
    const auto *row = currentConnection(entry);
    const auto backend = secrets.status().backend;
    if (!row->credentials.contains({row->credentialFingerprint, slot, backend})) {
        recordCredentials(*row, {slot}, backend,
            [this, id = row->extension, permit, selection = backendRevision, generation, operation, params, incoming, reply = std::move(reply)](bool ok) mutable {
                if (!incoming->active()) return;
                if (!*permit) { reply({}, QStringLiteral("stale_connection")); return; }
                if (selection != backendRevision) { reply({}, QStringLiteral("canceled")); return; }
                if (!ok) { reply({}, QStringLiteral("storage_unavailable")); return; }
                requestSecret(*find(id), generation, operation, params, incoming, std::move(reply));
            });
        return;
    }
    std::string value;
    if (put) {
        const Json *rawValue = jsonqt::findField(params, "value");
        const bool isStr = rawValue != nullptr && rawValue->is_string();
        if (isStr) {
            value = rawValue->get_ref<const std::string &>();
        }
        const bool validSecret = isStr && !value.empty() && value.size() <= ExtensionSecrets::maxValueBytes
            && secretText(value).has_value();
        if (!validSecret) {
            ExtensionSecrets::wipe(value);
            reply({}, QStringLiteral("invalid_secret_request"));
            return;
        }
    }

    const auto id = entry.manifest.status.id;
    const muzaiten::native::Deadline deadline(incoming->remainingMs());
    secrets.request(id.toStdString(), row->credentialFingerprint.toStdString(), ref->id.toStdString(),
        slot.toStdString(), operation, std::move(value), deadline,
        [incoming, permit] { return *permit && incoming->active(); },
        [this, id, ref = *ref, generation, operation, incoming, permit, reply = std::move(reply)]
        (ExtensionSecrets::Result result, std::string_view bytes) {
            if (!incoming->active()) return;
            const auto *current = find(id);
            if (!current || !*permit || !currentSecretBinding(*current, generation, ref)) {
                reply({}, QStringLiteral("stale_connection"));
                return;
            }
            using Result = ExtensionSecrets::Result;
            switch (result) {
            case Result::Missing: reply({}, QStringLiteral("secret_missing")); return;
            case Result::Locked: reply({}, QStringLiteral("secret_locked")); return;
            case Result::Denied: reply({}, QStringLiteral("secret_denied")); return;
            case Result::ReadOnly: reply({}, QStringLiteral("storage_read_only")); return;
            case Result::Damaged: reply({}, QStringLiteral("storage_damaged")); return;
            case Result::Unsupported: reply({}, QStringLiteral("storage_unsupported")); return;
            case Result::AuthenticationFailed: reply({}, QStringLiteral("secret_locked")); return;
            case Result::Unavailable:
            case Result::WrongProfile:
            case Result::InvalidPassphrase:
            case Result::VolatileDestination:
            case Result::Conflict: reply({}, QStringLiteral("storage_unavailable")); return;
            case Result::Busy: reply({}, QStringLiteral("storage_busy")); return;
            case Result::Cancelled: reply({}, QStringLiteral("canceled")); return;
            case Result::Ok: break;
            }
            auto response = ref.toJson();
            if (operation == ExtensionSecrets::Operation::Get) {
                if (!secretText(bytes).has_value()) { reply({}, QStringLiteral("storage_unavailable")); return; }
                response["value"] = std::string(bytes.data(), static_cast<std::size_t>(bytes.size()));
            }
            reply(std::move(response), {});
        });
}

void ExtensionHost::Impl::requested(const QString &id, quint64 generation, const QString &method, const Json &params,
               const std::shared_ptr<ExtensionProcess::Incoming> &incoming, ExtensionProcess::IncomingReply reply)
{
    auto *entry = find(id);
    if (!entry || !live(*entry, generation) || shuttingDown) { reply({}, QStringLiteral("extension_unavailable")); return; }
    if (const auto operation = secretMethod(method)) {
        requestSecret(*entry, generation, *operation, params, incoming, std::move(reply));
        return;
    }
    if (method == ExtensionSignIn::capability) {
        if (!entry->manifest.status.granted.contains(ExtensionSignIn::capability))
            reply({}, QStringLiteral("capability_denied"));
        else if (entry->signIn && (!entry->signIn->active() || ExtensionConnectionRef::read(params) != entry->binding))
            reply({}, QStringLiteral("stale_interaction"));
        else if (!entry->signIn || !signInAvailable(*entry))
            reply({}, QStringLiteral("interaction_unavailable"));
        else
            entry->signIn->request(params, incoming, std::move(reply));
        return;
    }
    if (method == QStringLiteral("library.read")) {
        requestLibraryRead(*entry, generation, params, incoming, std::move(reply));
        return;
    }
    if (method == QStringLiteral("library.command")) {
        requestLibraryCommand(*entry, generation, params, incoming, std::move(reply));
        return;
    }
    if (method != QStringLiteral("connections.open")) { reply({}, QStringLiteral("unknown_method")); return; }
    const auto rejectOpen = [&](const QString &code) {
        if (!entry->binding && !entry->opening) {
            failPendingScoped(*entry, code, QStringLiteral("Extension connection could not be opened"));
            failPendingTrackThumbs(id);
        }
        reply({}, code);
    };
    if (!entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
        rejectOpen(QStringLiteral("capability_denied")); return;
    }
    if (!initialized || !backlogsLoaded) { rejectOpen(QStringLiteral("storage_unavailable")); return; }
    if (entry->opening || entry->removing || entry->updating) { rejectOpen(QStringLiteral("connection_busy")); return; }
    const auto account = jsonqt::qstr(params, "account");
    const auto name = jsonqt::qstr(params, "name");
    if (account.isEmpty() || account == ExtensionCatalogue::extensionOwnerAccountToken
        || account.toUtf8().size() > 512 || account.contains(QChar::Null)
        || name.isEmpty() || name.size() > 80 || name.contains(QChar::Null)) {
        rejectOpen(QStringLiteral("invalid_connection")); return;
    }
    if ((jsonqt::hasField(params, "connection") || jsonqt::hasField(params, "generation"))
        && (!entry->binding || ExtensionConnectionRef::read(params) != entry->binding)) {
        rejectOpen(QStringLiteral("stale_connection")); return;
    }
    entry->opening = incoming;
    clearLibraryCursors(*entry);
    invalidateCatalogue(*entry, u"stale_connection"_s);
    invalidateSecretBinding(*entry);
    invalidateSignIn(*entry);
    q->extensionsChanged();
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::Open;
    operation.extension = id;
    operation.fingerprint = entry->manifest.fingerprint;
    operation.ref = entry->binding.value_or(ExtensionConnectionRef{});
    const QByteArray acctUtf8 = account.toUtf8();
    const auto acctDigest = muzaiten::native::sha256Bytes(
        std::string_view(acctUtf8.constData(), static_cast<size_t>(acctUtf8.size())));
    operation.accountHash = QByteArray(reinterpret_cast<const char *>(acctDigest.data()),
                                       static_cast<qsizetype>(acctDigest.size()));
    operation.allowAfterRemoval = entry->allowAfterRemoval;
    if (entry->reopenOnly) operation.reopenOnly = entry->binding ? entry->binding : entry->reopenOnly;
    operation.stillRequested = [incoming] { return incoming->active(); };
    outbox.connections(std::move(operation), [this, id, generation, incoming, reply = std::move(reply)](auto rows, QString code) {
        auto *updated = find(id);
        if (!updated) return;
        if (updated->opening == incoming) updated->opening.reset();
        const bool sameGen = updated->generation == generation;
        if (code.isEmpty()) {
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
                if (!updated->errorConnection.isEmpty() && updated->errorConnection != row->status.ref.id)
                    updated->accountErrors.clear();
                updated->binding = row->status.ref;
                updated->reportWakeAttempted = false;
                refreshServiceRouting(true);
                mediaResolver.notifySourceReadinessChanged(id, row->status.ref.id, true, {}, {});
                reply(row->status.ref.toJson(), {});
                flushPendingScoped(*updated);
                deliver(id);
                if (!pendingTrackThumbs.isEmpty()) {
                    post([this] { pumpPendingTrackThumbnails(); });
                }
            } else if (sameGen && !updated->binding) {
                const QString failCode = !incoming->active()
                    ? (incoming->remainingMs() <= 0 ? QStringLiteral("timeout") : QStringLiteral("canceled"))
                    : QStringLiteral("stale_connection");
                failPendingScoped(*updated, failCode, QStringLiteral("Extension connection could not be opened"));
                failPendingTrackThumbs(id);
            }
            q->extensionsChanged();
        } else {
            if (live(*updated, generation) && updated->reopenOnly && code == u"stale_connection"_s) {
                updated->reopenRejected = true;
                q->extensionsChanged();
            }
            if (sameGen) {
                failPendingScoped(*updated, code, QStringLiteral("Extension connection could not be opened"));
                failPendingTrackThumbs(id);
            }
            reply({}, code);
            if (code == QStringLiteral("storage_unavailable"))
                storageFailure(QStringLiteral("Extension connection could not be saved"));
        }
        scheduleWakes();
    });
}

void ExtensionHost::Impl::notified(const QString &id, quint64 generation, const QString &name, const Json &data)
{
    auto *entry = find(id);
    if (!entry || !live(*entry, generation) || shuttingDown || !data.is_object()) return;
    auto &status = entry->manifest.status;
    const auto ref = ExtensionConnectionRef::read(data);
    const bool scoped = data.contains("connection") || data.contains("generation");
    if (scoped && (!ref || ref != entry->binding || entry->removing)) return;
    if (name == QStringLiteral("status")) {
        if (entry->binding && !entry->removing) {
            if (data.contains("account_label"))
                entry->accountLabel = plainText(jsonqt::qstr(data, "account_label")).left(120);
            if (data.contains("account_handle"))
                entry->accountHandle = plainText(jsonqt::qstr(data, "account_handle")).left(120);
        }
        if (const Json *avatarVal = jsonqt::findField(data, "account_avatar")) {
            const auto nextAvatar = entry->binding
                ? ExtensionArtworkDescriptor::parse(*avatarVal)
                : std::nullopt;
            if (entry->accountAvatar != nextAvatar) {
                entry->accountAvatar = nextAvatar;
                retireUnauthorizedAccountAvatars(*entry);
            }
        }
        const auto stateName = jsonqt::qstr(data, "state");
        if (!data.contains("capability")) {
            if (scoped) return;
            const bool ready = stateName == QStringLiteral("ready");
            status.state = ready ? ExtensionStatus::State::Ready : ExtensionStatus::State::NeedsAttention;
            status.message = ready ? QString() : QStringLiteral("Extension needs attention");
        } else {
            const auto cap = jsonqt::qstr(data, "capability");
            const auto state = ExtensionReadiness::parseState(stateName);
            if (!state || !status.granted.contains(cap)) return;
            if (*state == ExtensionReadiness::State::NeedsSignIn) {
                if (entry->accountAvatar.has_value() || !entry->listedAccountAvatars.isEmpty()) {
                    entry->accountAvatar.reset();
                    entry->listedAccountAvatars.clear();
                    retireUnauthorizedAccountAvatars(*entry);
                }
            }
            auto reason = jsonqt::qstr(data, "reason");
            if (reason != QStringLiteral("storage_unavailable")
                && reason != QStringLiteral("upstream_unavailable")
                && ExtensionProcess::publicReason(reason).isEmpty()) {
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
            status.readiness.append(value);
            serviceReadinessChanged(*entry, cap);
            if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                entry->signIn->end(ExtensionSignIn::State::Unavailable);
        }
        q->extensionsChanged();
        return;
    }
    if (name == QStringLiteral("lease.invalidated")) {
        if (!status.granted.contains(QStringLiteral("lease"))) return;
        if (status.granted.contains(QStringLiteral("connections")) && (!scoped || !ref || ref != entry->binding))
            return;
        const QString leaseId = jsonqt::qstr(data, "lease");
        const QString reason = normalizeLeaseInvalidationReason(jsonqt::qstr(data, "reason"));
        invalidateLeases(*entry, leaseId, reason, ref ? ref->id : QString{});
        return;
    }
    if (!ref || !status.granted.contains(QStringLiteral("work.status"))) return;
    ExtensionWorkStatus work;
    int pending = 0, unknown = 0;
    if (!workCount(jsonqt::findField(data, "active"), work.active)
        || !workCount(jsonqt::findField(data, "pending"), pending)) return;
    work.pending = pending;
    if (const Json *unknownVal = jsonqt::findField(data, "unknown")) {
        if (!workCount(unknownVal, unknown) || unknown > pending) return;
        work.unknown = unknown;
    }
    if (const Json *wake = jsonqt::findField(data, "next_wake_ms");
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
    outbox.connections(std::move(operation), [this, id, generation, ref, work](auto rows, QString code) {
        auto *updated = find(id);
        if (!updated) return;
        --updated->workWrites;
        if (!code.isEmpty()) {
            if (code == QStringLiteral("storage_unavailable"))
                storageFailure(QStringLiteral("Extension work status could not be saved"));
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
    failPendingScoped(entry, QStringLiteral("stale_connection"), QStringLiteral("Extension connection was removed"));
    failPendingTrackThumbs(entry.manifest.status.id);
    invalidateCatalogue(entry, u"stale_connection"_s);
    invalidateSecretBinding(entry);
    invalidateSignIn(entry);
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::Remove;
    const auto id = operation.extension = row->extension;
    operation.fingerprint = row->fingerprint;
    operation.ref = ref;
    outbox.connections(std::move(operation), [this, id, ref](auto rows, QString code) {
        auto *updated = find(id);
        if (!updated) return;
        updated->removing = false;
        if (!code.isEmpty()) {
            storageFailure(QStringLiteral("Extension connection could not be removed"));
            scheduleWakes();
            return;
        }
        updated->connections = std::move(rows);
        updated->allowAfterRemoval = false;
        scheduleCredentialCleanup();
        if (updated->binding == ref) invalidateBinding(*updated, QStringLiteral("connection_removed"));
        q->extensionsChanged();
        scheduleWakes();
    });
    scheduleWakes();
    return true;
}

qint64 ExtensionHost::Impl::wakeAt(const Entry &entry) const
{
    const auto *row = currentConnection(entry);
    using State = ExtensionStatus::State;
    const auto &status = entry.manifest.status;
    if (!backlogsLoaded || shuttingDown || !entry.enabled || entry.blocked || entry.waking || entry.wakeFailed
        || entry.removing || entry.opening || (entry.process && entry.process->running() && !entry.process->ready())
        || status.state == State::Starting || status.state == State::NeedsApproval
        || status.state == State::Refused || !status.granted.contains(QStringLiteral("work.status"))
        || !status.granted.contains(QStringLiteral("connections")) || !row
        || row->fingerprint != entry.manifest.fingerprint || row->status.work.nextWakeMs == 0) return 0;
    if (entry.process && entry.process->ready() && entry.binding != row->status.ref) return 0;
    return std::max(row->status.work.nextWakeMs, entry.retryAt);
}

void ExtensionHost::Impl::scheduleWakes()
{
    qint64 earliest = 0;
    for (const auto &[id, entry] : entries) {
        const qint64 when = wakeAt(entry);
        if (when && (!earliest || when < earliest)) earliest = when;
    }
    if (!earliest) { wakeTimer.stop(); return; }
    wakeTimer.start(static_cast<int>(std::clamp<qint64>(earliest - wakeNow(), 0, std::numeric_limits<int>::max())));
}

void ExtensionHost::Impl::serviceWakes()
{
    for (auto &[id, entry] : entries) {
        const qint64 when = wakeAt(entry);
        if (!when || when > wakeNow() || !start(entry)) continue;
        if (entry.process->ready()) consumeWake(entry);
    }
    scheduleWakes();
}

void ExtensionHost::Impl::consumeWake(Entry &entry)
{
    const qint64 when = wakeAt(entry);
    if (!when || when > wakeNow() || !eligible(entry)) return;
    const auto &row = *currentConnection(entry);
    entry.waking = true;
    ExtensionConnectionOperation operation;
    operation.kind = ExtensionConnectionOperation::Kind::ConsumeWake;
    const auto id = operation.extension = row.extension;
    operation.fingerprint = row.fingerprint;
    operation.ref = row.status.ref;
    operation.work.nextWakeMs = row.status.work.nextWakeMs;
    outbox.connections(std::move(operation), [this, id](auto rows, QString code) {
        auto *updated = find(id);
        if (!updated) return;
        updated->waking = false;
        if (code.isEmpty()) {
            updated->connections = std::move(rows);
            q->extensionsChanged();
        } else if (code == QStringLiteral("storage_unavailable")) {
            updated->wakeFailed = true;
            storageFailure(QStringLiteral("Extension wake could not be saved"));
        }
        scheduleWakes();
    });
}

void ExtensionHost::Impl::storageFailure(const QString &problem)
{
    storageHealthy = false;
    storageError = error = problem;
    for (auto &[id, entry] : entries) entry.manifest.status.lastError = problem;
    q->notice(problem, 12000);
    q->extensionsChanged();
}

void ExtensionHost::Impl::refresh()
{
    if (!initialized || checkingFingerprints || refreshPending || shuttingDown) return;
    refreshPending = true;
    outbox.backlogs([this](QVector<ExtensionBacklog> values, QString problem) {
        refreshPending = false;
        if (!problem.isEmpty()) {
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
            if (!find(value.extension)) q->notice(QStringLiteral("Reports are retained for an uninstalled extension"), 12000);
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
        || entry.manifest.status.message == QStringLiteral("Duplicate extension identifier")) return false;
    const auto &previous = entry.manifest.status;
    if (previous.state == current.status.state && previous.lastError == current.status.lastError
        && previous.missingRequirements == current.status.missingRequirements) return true;
    entry.enabled = false;
    replaceProcess(entry, current.status.compatibilityMessage());
    clearCheckedProvenance(entry);
    clearBinding(entry, QStringLiteral("extension_disabled"));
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
        && entry.retryAt <= now();
}

bool ExtensionHost::Impl::dispatchArtworkClear(Entry &entry)
{
    if (shuttingDown || !entry.enabled || entry.blocked || entry.removing || entry.idleStopping
        || !entry.process || !entry.process->ready()
        || !entry.manifest.status.granted.contains(ExtensionArtwork::capability))
        return false;
    const std::string key = artworkClearKey(entry.manifest.status.id).toStdString();
    const std::string token = settings.setting(key);
    if (token.empty()) return false;
    entry.process->request(++nextRequest, u"resource.clear_cache"_s, Json::object(), ExtensionArtwork::deadlineMs,
        [this, key, token](Async::Result<Json> reply) {
            // A late receipt may only retire its own request. Unsupported helpers
            // have no blob-clear contract. Transient failures retry on next launch.
            if ((reply.error.code == "unknown_method"
                 || (reply.ok() && reply.value && jsonqt::boolField(*reply.value, "cleared", false)))
                && settings.setting(key) == token)
                settings.removeSetting(key);
        });
    return true;
}

bool ExtensionHost::Impl::start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly)
{
    if (!eligible(entry)) return false;
    if (entry.process && entry.process->running()) return true;
    const auto reread = ExtensionManifestReader::read(entry.manifest.path);
    if (recordIncompatibility(entry, reread)) return false;
    const auto release = releaseRecordFor(releases, entry.manifest.status.id);
    const bool managedFilesValid = release.empty()
        || entry.manifest.path != releases.manifest(entry.manifest.status.id, release)
        || releases.verifyManagedFiles(entry.manifest.status.id, release);
    if (!managedFilesValid || !reread.valid || reread.fingerprint != entry.manifest.fingerprint
        || readApproval(QString::fromStdString(settings.setting(approvalKey(entry.manifest.status.id).toStdString()))).fingerprint != reread.fingerprint) {
        failPendingScoped(entry, QStringLiteral("extension_unavailable"),
                          QStringLiteral("Extension requires approval before starting"));
        failPendingTrackThumbs(entry.manifest.status.id);
        entry.manifest.status.granted.clear();
        entry.manifest.status.state = ExtensionStatus::State::NeedsApproval;
        entry.manifest.status.message = !managedFilesValid
            ? u"Managed files changed. Install a verified release again."_s
            : QStringLiteral("Manifest or executable changed; explicit approval is required");
        if (entry.manifest.status.outboxBacklog > 0)
            q->notice(QStringLiteral("Extension changed or was removed; pending reports are retained"), 12000);
        q->extensionsChanged();
        return false;
    }
    if (entry.process) {
        auto dead = std::move(entry.process);
        loop->post([dead = std::move(dead)]() mutable { dead.reset(); });
    }
    entry.reopenOnly = std::move(reopenOnly);
    entry.reopenRejected = false;
    const QString id = entry.manifest.status.id;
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
    entry.deliveredSettings = entry.manifest.status.settings.isEmpty()
        ? std::nullopt : std::optional<Json>(effectiveSettings);
    process->speculativeLeaseCount = [this, id, generation]() -> qsizetype {
        const auto *current = find(id);
        if (!current || current->generation != generation) return 0;
        return std::ranges::count_if(current->leases, &MediaLease::speculative);
    };
    entry.manifest.status.state = ExtensionStatus::State::Starting;
    syncMaintenanceTimer();
    process->releaseAbandonedLease = [this, id, generation](const QString &leaseId, const QString &occurrence,
                                                            const std::optional<ExtensionConnectionRef> &scope, bool speculative) {
        MediaLease lease;
        lease.speculative = speculative;
        lease.extensionId = id.toStdString();
        lease.leaseId = leaseId.toStdString();
        lease.occurrenceId = occurrence.toStdString();
        lease.processGeneration = generation;
        if (scope) {
            lease.connectionId = scope->id.toStdString();
            lease.connectionGeneration = scope->generation;
        }
        releaseLease(lease);
    };
    process->accountReply = [this, id, generation](const QString &method,
            const std::optional<ExtensionConnectionRef> &scope, const QString &code) {
        auto *current = find(id);
        if (!current || !live(*current, generation) || current->removing || current->opening
            || (scope && scope != current->binding)) return;
        if (code.isEmpty()) {
            if (!current->accountErrors.remove(method)) return;
        } else {
            if (current->accountErrors.value(method) == code) return;
            current->accountErrors.insert(method, code);
            current->errorConnection = scope ? scope->id : QString{};
        }
        refreshServiceRouting(true);
        q->extensionsChanged();
    };
    process->becameReady = [this, id, generation] {
        auto *current = find(id);
        if (!current || current->generation != generation) return;
        if (current->checkingLaunch) finishLaunch(id);
        current->manifest.status.state = ExtensionStatus::State::Ready;
        current->manifest.status.message.clear();
        current->idleSince = now();
        dispatchArtworkClear(*current);
        mediaResolver.notifySourceReadinessChanged(id, {}, true, {}, {});
        q->extensionsChanged();
        scheduleWakes();
        deliver(id);
    };
    process->stopped = [this, id, generation](QString reason, bool crashed) {
        auto *current = find(id);
        if (!current || current->generation != generation) return;
        if (current->checkingLaunch && !shuttingDown) {
            QString code = u"handshake_failed"_s;
            if (reason == u"extension_failed_to_start") code = u"launch_failed"_s;
            if (reason == u"extension_hello_timeout") code = u"handshake_timeout"_s;
            post([this, id, generation, code] {
                auto *failed = find(id);
                if (failed && failed->checkingLaunch && failed->generation == generation) rollbackRelease(id, code);
            });
        }
        current->fetching = false;
        current->idleStopping = false;
        current->opening.reset();
        current->deliveredSettings.reset();
        invalidateCatalogue(*current, reason == u"extension_protocol_error"_s
            ? u"invalid_catalogue_reply"_s : u"extension_unavailable"_s, false);
        failPendingScoped(*current, QStringLiteral("extension_unavailable"),
                          QStringLiteral("Extension stopped before its connection opened"));
        failPendingTrackThumbs(id);
        current->artworkRoot.reset();
        clearBinding(*current, QStringLiteral("extension_exited"));
        current->allowAfterRemoval = false;
        current->manifest.status.readiness.clear();
        current->delivered.clear();
        if (crashed && !shuttingDown && current->enabled) {
            auto &crashes = current->crashes;
            crashes.erase(std::remove_if(crashes.begin(), crashes.end(), [](qint64 t) { return now() - t > 120000; }), crashes.end());
            crashes.append(now());
            current->blocked = current->blocked || crashes.size() >= 3;
            constexpr qint64 delays[] = {1000, 5000, 30000};
            current->retryAt = now() + delays[std::min<qsizetype>(crashes.size() - 1, 2)];
            current->manifest.status.state = current->blocked ? ExtensionStatus::State::Crashed : ExtensionStatus::State::Stopped;
            current->manifest.status.lastError = reason;
            current->manifest.status.message = current->blocked ? QStringLiteral("Repeated failures; re-enable to retry") : QStringLiteral("Extension stopped; retry is delayed");
            if (current->blocked) q->notice(QStringLiteral("An extension stopped after repeated failures"), 12000);
        } else if (!current->blocked) current->manifest.status.state = current->enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
        q->extensionsChanged();
        auto waiting = std::exchange(current->idleMediaRequests, {});
        for (auto &req : waiting) {
            if (requests.remove(req.id))
                request(id, QStringLiteral("media.resolve"), req.params,
                        std::move(req.done), req.timingAttempt, req.id);
        }
        scheduleWakes();
        if (shuttingDown) checkShutdown();
    };
    process->acknowledged = [this, id, generation](qint64 seq) { acknowledge(id, generation, seq); };
    process->notified = [this, id, generation](QString name, Json data) {
        notified(id, generation, name, data);
    };
    process->requested = [this, id, generation](QString method, Json params, auto incoming, auto reply) {
        requested(id, generation, method, params, incoming, std::move(reply));
    };
    q->extensionsChanged();
    if (!process->start()) {
        entry.deliveredSettings.reset();
        return false;
    }
    return true;
}

Async::RequestId ExtensionHost::Impl::requestTrackAction(const QString &id, const QString &method, Json params,
                                    const QString &accountPin, std::function<void(Async::Result<Json>)> done,
                                    bool requireAccountPin)
{
    const auto connection = q->serviceRouting()->connectionForAccountPin(id.toStdString(), accountPin.toStdString());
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

Async::RequestId ExtensionHost::Impl::request(const QString &id, const QString &method, const Json &params,
                         std::function<void(Async::Result<Json>)> done, quint64 timingAttempt,
                         Async::RequestId deferredId)
{
    const auto requestId = deferredId ? deferredId : ++nextRequest;
    auto *entry = find(id);
    const bool media = method == QStringLiteral("media.resolve");
    if (media && entry && entry->idleStopping && eligible(*entry)) {
        // The next resolve belongs to the replacement process generation.
        requests.insert(requestId, id);
        entry->idleMediaRequests.push_back({requestId, params, std::move(done), timingAttempt});
        return requestId;
    }
    const QString capability = method == QStringLiteral("actions.invoke")
        ? QStringLiteral("actions")
        : (method == QStringLiteral("lease.check") || method == QStringLiteral("lease.release"))
            ? QStringLiteral("lease")
            : (method == QStringLiteral("playlists.list") || method == QStringLiteral("playlists.read")
               || method == QStringLiteral("playlists.apply_diff") || method == QStringLiteral("track.feedback"))
                ? QStringLiteral("playlists.write")
                : (method == QStringLiteral("radio.start") || method == QStringLiteral("radio.next")
                   || method == QStringLiteral("radio.tune"))
                    ? QStringLiteral("radio")
                    : (method == QStringLiteral("accounts.list") || method == QStringLiteral("accounts.switch"))
                        ? QStringLiteral("connections")
                        : method;
    const bool usesConnections = entry && entry->manifest.status.granted.contains(QStringLiteral("connections"));
    const auto *storedConn = entry ? currentConnection(*entry) : nullptr;
    const bool hasStoredConn = storedConn && storedConn->fingerprint == entry->manifest.fingerprint;
    const bool connectionRequiredFeature = media
        || capability == QStringLiteral("playlists.write")
        || capability == QStringLiteral("radio")
        || method == QStringLiteral("accounts.list")
        || method == QStringLiteral("accounts.switch");
    const bool connectionScopedMethod = connectionRequiredFeature
        || method == QStringLiteral("actions.invoke");
    const auto expectedId = jsonqt::qstr(params, "connection");
    const auto expectedBinding = entry && entry->binding ? entry->binding
        : hasStoredConn ? std::optional{storedConn->status.ref} : std::nullopt;
    const bool wrongAccount = !expectedId.isEmpty() && (!usesConnections || !expectedBinding
        || expectedBinding->id != expectedId);
    const QString account = expectedBinding ? expectedBinding->id : QString{};
    const QString purpose = jsonqt::qstr(params, "purpose");
    const bool speculative = media && (purpose == QStringLiteral("prefetch")
        || purpose == QStringLiteral("prepare-next"));
    if (entry && media && !wrongAccount) {
        if (const auto readiness = explicitCapabilityReadiness(*entry, QStringLiteral("media.resolve"));
            readiness && readiness->state != ExtensionReadiness::State::Ready) {
            QString code;
            QString message;
            switch (readiness->state) {
            case ExtensionReadiness::State::NeedsSignIn:
                code = QStringLiteral("needs_sign_in");
                message = QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.");
                break;
            case ExtensionReadiness::State::Degraded:
                code = readiness->reason.isEmpty() ? QStringLiteral("degraded") : readiness->reason;
                message = QStringLiteral("Extension playback is unavailable (%1)").arg(code);
                break;
            case ExtensionReadiness::State::Unavailable:
                code = readiness->reason == QStringLiteral("storage_unavailable")
                    ? readiness->reason : QStringLiteral("unavailable");
                message = code == QStringLiteral("storage_unavailable")
                    ? QStringLiteral("Extension report storage is unavailable")
                    : (!readiness->reason.isEmpty()
                        ? QStringLiteral("Extension playback is unavailable (%1)").arg(readiness->reason)
                        : QStringLiteral("Extension playback is unavailable (unavailable)"));
                break;
            case ExtensionReadiness::State::Ready:
                break;
            }
            Async::Error err{code.toStdString(), message.toStdString()};
            err.reason = ExtensionProcess::publicReason(readiness->reason).toStdString();
            post([requestId, err = std::move(err), done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {}, std::move(err)});
            });
            return requestId;
        }
        const QString accountKey = expectedBinding
            ? expectedBinding->id + QLatin1Char(':') + QString::number(expectedBinding->generation) : QString{};
        if (entry->speculativeAccount != accountKey) {
            entry->speculativeAccount = accountKey;
            entry->speculativeBlockedUntil = 0;
            entry->lastSpeculativeResolveAt = 0;
        }
        if (purpose == QStringLiteral("play")) {
            entry->speculativeBlockedUntil = 0;
            const auto pending = entry->speculativeResolves.values();
            for (const auto pendingId : pending) cancel(pendingId);
            const auto held = entry->leases.values();
            for (const auto &lease : held) if (lease.speculative) releaseLease(lease);
        }
        if (speculative) {
            const auto &cap = entry->manifest.status.streamingCapacity;
            const int depth = purpose == QStringLiteral("prepare-next")
                ? 1 : jsonqt::intField(params, "prefetch_depth", 0);
            const qint64 current = monotonicNow();
            const bool prefetchOff = purpose == ExtensionProtocol::prefetch
                && !entry->manifest.negotiatedFeatures.contains(ExtensionProtocol::prefetch);
            const bool paused = prefetchOff || entry->speculativeBlockedUntil == -1
                || entry->speculativeBlockedUntil > current;
            const bool full = depth < 0 || depth > cap.maxPrefetchDepth
                || !entry->speculativeResolves.isEmpty()
                || entry->leases.size() + std::ranges::count(entry->pendingLeaseResolves, account) >= cap.peakLiveLeases
                || entry->readCount(account) >= cap.concurrentReads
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
    if (wrongAccount || !entry || !entry->manifest.status.granted.contains(capability)
        || (entry->binding && (entry->opening || entry->removing))
        || (usesConnections && entry->removing && (connectionScopedMethod || hasStoredConn))
        || (deferForConnection && reopenRejectedLive)
        || (connectionRequiredFeature && usesConnections && !entry->binding && !hasStoredConn)
        || !start(*entry, deferForConnection ? expectedBinding : std::nullopt)) {
        const std::string code = (wrongAccount || (deferForConnection && reopenRejectedLive))
            ? "stale_connection"
            : (connectionRequiredFeature && usesConnections && entry && !entry->binding && !hasStoredConn)
            ? "needs_sign_in" : "extension_unavailable";
        post([requestId, code, done = std::move(done)]() mutable {
            done({requestId, 0, Async::Status::Failed, {}, {code, "Extension is unavailable or needs approval"}});
        });
        return requestId;
    }
    requests.insert(requestId, id);
    if (speculative) {
        entry->speculativeResolves.insert(requestId);
        entry->lastSpeculativeResolveAt = monotonicNow();
    }
    if (media) {
        if (entry->manifest.status.granted.contains(QStringLiteral("lease")))
            entry->pendingLeaseResolves.insert(requestId, account);
        entry->mediaResolves.insert(requestId);
        auto original = std::move(done);
        done = [this, id, requestId, speculative, account = entry->speculativeAccount,
                callback = std::move(original)](Async::Result<Json> result) mutable {
            if (auto *current = find(id)) {
                current->mediaResolves.remove(requestId);
                scheduleAutoUpdate();
                current->pendingLeaseResolves.remove(requestId);
                current->speculativeResolves.remove(requestId);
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
        (method == QStringLiteral("actions.invoke")
         || method == QStringLiteral("playlists.read")
         || method == QStringLiteral("playlists.apply_diff"))
            ? 30000
            : (method == QStringLiteral("accounts.list") || method == QStringLiteral("accounts.switch"))
                ? 15000 : 8000;
    if (deferForConnection) {
        entry->pendingScoped.append({requestId, entry->generation, method, *expectedBinding, params,
                                     std::move(done), monotonicNow() + requestDeadlineMs, timingAttempt});
        syncMaintenanceTimer();
        return requestId;
    }
    Json scoped = params.is_object() ? params : Json::object();
    if (entry->binding) {
        const auto context = entry->binding->toJson();
        for (auto it = context.begin(); it != context.end(); ++it) scoped[it.key()] = it.value();
    }
    entry->process->request(requestId, method, scoped, requestDeadlineMs, [this, requestId, done = std::move(done)](auto result) mutable {
        requests.remove(requestId);
        done(std::move(result));
    }, timingAttempt);
    return requestId;
}

void ExtensionHost::Impl::cancel(Async::RequestId requestId)
{
    if (artwork.contains(requestId)) {
        abandonArtwork(requestId, u"canceled"_s);
        return;
    }
    for (auto it = catalogue.cbegin(); it != catalogue.cend(); ++it) {
        if (!it->pending || it->pending->id != requestId) continue;
        abandonCatalogue(it.key(), u"canceled"_s);
        return;
    }
    auto *entry = find(requests.value(requestId));
    if (entry) {
        for (auto it = entry->idleMediaRequests.begin(); it != entry->idleMediaRequests.end(); ++it) {
            if (it->id != requestId) continue;
            auto done = std::move(it->done);
            entry->idleMediaRequests.erase(it);
            requests.remove(requestId);
            post([requestId, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Canceled, {},
                      {"canceled", "Extension request canceled"}});
            });
            return;
        }
        for (qsizetype i = 0; i < entry->pendingScoped.size(); ++i) {
            if (entry->pendingScoped[i].id != requestId) continue;
            auto canceled = std::move(entry->pendingScoped[i]);
            entry->pendingScoped.removeAt(i);
            requests.remove(requestId);
            post([requestId, done = std::move(canceled.done)]() mutable {
                if (done) done({requestId, 0, Async::Status::Canceled, {},
                                {"canceled", "Extension request canceled"}});
            });
            return;
        }
        if (entry->process) entry->process->cancel(requestId);
    }
}

QString ExtensionHost::Impl::reportReason(const Entry &entry, const ExtensionReportGroup &group)
{
    const auto &grants = entry.manifest.status.granted;
    const auto *row = currentConnection(entry);
    if (!group.connection.isEmpty() && (!row || row->status.ref.id != group.connection))
        return u"retired"_s;
    const bool scoped = grants.contains(u"connections"_s);
    if (group.connection.isEmpty() && (entry.connections.size() > 1 || (!row && scoped)
        || (!scoped && !entry.connections.isEmpty()))) return u"unbound"_s;
    if (!entry.enabled || entry.blocked || entry.updating || !grants.contains(u"playback.report"_s)
        || (!scoped && !group.connection.isEmpty())) return u"unavailable"_s;
    if (scoped && (entry.removing || entry.opening || !row || row->fingerprint != entry.manifest.fingerprint
        || entry.binding != row->status.ref)) return u"disconnected"_s;
    return u"pending"_s;
}

bool ExtensionHost::Impl::reportWork(const Entry &entry)
{
    return std::ranges::any_of(entry.reports, [&entry](const auto &group) {
        if (!group.count) return false;
        const auto reason = reportReason(entry, group);
        if (reason == u"pending") return true;
        // A saved binding gets one scoped wake. A refused or absent handshake
        // leaves it disconnected until a connection is explicitly established.
        const auto *row = currentConnection(entry);
        return reason == u"disconnected" && row && row->fingerprint == entry.manifest.fingerprint
            && !entry.reportWakeAttempted && !entry.binding && !entry.opening && !entry.removing
            && (!entry.process || !entry.process->running());
    });
}

bool ExtensionHost::Impl::canRetryReport(const Entry &entry, const ExtensionReportGroup &group)
{
    return reportReason(entry, group) == u"pending" && !entry.idleStopping
        && (!group.connection.isEmpty() || !entry.manifest.status.granted.contains(u"connections"_s));
}

QString ExtensionHost::Impl::reportTarget(const Entry &entry, const ExtensionReportGroup &group)
{
    const auto *row = currentConnection(entry);
    const Json scope = Json::array({
        jsonqt::jstr(entry.reportScope),
        jsonqt::jstr(group.extension),
        jsonqt::jstr(group.connection),
        jsonqt::jstr(QString::number(group.lastSequence)),
        group.count,
        group.visible,
        group.oldestMs,
        row ? row->status.ref.toJson() : Json::object(),
        static_cast<qint64>(entry.connections.size()),
        jsonqt::jstr(QString::number(entry.deliveryEpoch)),
        jsonqt::jstr(reportReason(entry, group)),
    });
    const std::string encoded = muzaiten::native::dumpJson(scope);
    const std::string hex = muzaiten::native::sha256Hex(encoded);
    return QString::fromLatin1(hex.data(), static_cast<qsizetype>(hex.size()));
}

Json ExtensionHost::Impl::reportGroups(const Entry &entry)
{
    Json groups = Json::array();
    for (const auto &group : entry.reports) {
        groups.push_back(Json{
            {"target", jsonqt::jstr(reportTarget(entry, group))},
            {"count", group.count},
            {"visible", group.visible},
            {"oldest_ms", group.oldestMs},
            {"connection", jsonqt::jstr(group.connection)},
            {"reason", jsonqt::jstr(reportReason(entry, group))},
            {"can_retry", canRetryReport(entry, group)},
        });
    }
    return groups;
}

void ExtensionHost::Impl::deliver(const QString &id)
{
    auto *entry = find(id);
    if (!initialized || !storageHealthy || !entry || (!eligible(*entry) && !shutdownDraining)
        || !entry->enabled || !entry->process || !entry->process->ready()
        || entry->managingReports || entry->fetching || entry->ackWriting || entry->delivered.size() >= 256
        || !entry->manifest.status.granted.contains(QStringLiteral("playback.report"))) return;
    const bool usesConnections = entry->manifest.status.granted.contains(QStringLiteral("connections"));
    if (!usesConnections && !entry->connections.isEmpty()) return;
    const auto *bound = currentConnection(*entry);
    if (usesConnections && (!entry->binding || entry->opening || entry->removing || !bound
        || bound->status.ref != *entry->binding || bound->fingerprint != entry->manifest.fingerprint)) return;
    entry->fetching = true;
    const auto generation = entry->generation;
    const auto epoch = entry->deliveryEpoch;
    const auto onEvents = [this, id, generation, epoch](QVector<ExtensionOutboxEvent> events, QString problem) {
        auto *current = find(id);
        if (!current || current->generation != generation || current->deliveryEpoch != epoch) return;
        current->fetching = false;
        if (!problem.isEmpty()) { storageFailure(problem); return; }
        if ((!eligible(*current) && !shutdownDraining) || !current->enabled
            || !current->process || !current->process->ready() || current->opening || current->removing
            || current->managingReports) return;
        for (const auto &event : events) {
            if (current->delivered.contains(event.sequence)) {
                current->lastSent = event.sequence;
                continue;
            }
            if (!current->process->sendEvent(event.sequence, event.data)) break;
            current->delivered.insert(event.sequence, event.connectionId);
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

void ExtensionHost::Impl::acknowledge(const QString &id, quint64 generation, qint64 seq)
{
    auto *entry = find(id);
    if (!entry || entry->generation != generation) return;
    if (seq <= entry->lastAck && entry->acknowledgedDelivered.contains(seq)) return;
    if (!entry->delivered.contains(seq)) {
        if (entry->retiredDelivery.contains(seq)) return;
        entry->manifest.status.lastError = QStringLiteral("extension_invalid_ack");
        entry->blocked = true;
        entry->manifest.status.state = ExtensionStatus::State::Refused;
        entry->process->stop();
        q->notice(QStringLiteral("Extension acknowledged a report it was not delivered"), 12000);
        q->extensionsChanged();
        return;
    }
    entry->ackWanted = std::max(entry->ackWanted, seq);
    if (entry->ackWriting) return;
    writeAck(id, generation);
}

void ExtensionHost::Impl::writeAck(const QString &id, quint64 generation)
{
    auto *entry = find(id);
    if (!entry || entry->generation != generation || (shuttingDown && !shutdownDraining)) return;
    entry->ackWriting = true;
    const auto seq = entry->ackWanted;
    const auto epoch = entry->deliveryEpoch;
    QVector<qint64> batch;
    for (const auto delivered : entry->delivered.keys())
        if (delivered <= seq) batch.append(delivered);
    if (batch.isEmpty()) {
        // A discard may have retired a queued acknowledgement during the preceding write.
        entry->ackWanted = entry->lastAck;
        entry->ackWriting = false;
        return;
    }
    outbox.acknowledge(id, std::move(batch), [this, id, generation, epoch, seq](bool ok, QString problem) {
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
        qint64 ackedCount = 0;
        for (auto it = current->delivered.begin(); it != current->delivered.end();) {
            if (it.key() <= seq) {
                current->acknowledgedDelivered.insert(it.key());
                if (shutdownDraining)
                    for (auto &group : current->reports)
                        if (group.connection == it.value() && group.count > 0) --group.count;
                it = current->delivered.erase(it);
                ++ackedCount;
            } else ++it;
        }
        if (shutdownDraining && ackedCount > 0) {
            current->manifest.status.outboxBacklog = std::max<qint64>(0, current->manifest.status.outboxBacklog - ackedCount);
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
    for (const auto &[id, entry] : entries) {
        if (!entry.pendingScoped.isEmpty()) return true;
        if (!entry.pendingReportAppends.isEmpty()) return true;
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
        const qint64 nowMs = now();
        const qint64 scopedNowMs = monotonicNow();
        for (qsizetype i = entry.pendingScoped.size() - 1; i >= 0; --i) {
            if (scopedNowMs < entry.pendingScoped[i].deadlineMs) continue;
            auto expired = std::move(entry.pendingScoped[i]);
            entry.pendingScoped.removeAt(i);
            requests.remove(expired.id);
            post([reqId = expired.id, done = std::move(expired.done)]() mutable {
                if (done) done({reqId, 0, Async::Status::Failed, {},
                                {"timeout", "Extension connection did not open in time"}});
            });
        }
        if (!pendingTrackThumbs.isEmpty()) {
            for (qsizetype i = pendingTrackThumbs.size() - 1; i >= 0; --i) {
                if (pendingTrackThumbs.at(i).extensionId != id) continue;
                if (pendingTrackThumbs.at(i).deadlineMs > 0 && nowMs >= pendingTrackThumbs.at(i).deadlineMs) {
                    PendingTrackThumb expired = pendingTrackThumbs.takeAt(i);
                    failTrackThumbJob(expired, QStringLiteral("timeout"));
                }
            }
        }
        if (!entry.backlogNotice && std::ranges::any_of(entry.reports, [nowMs](const auto &group) {
            return group.oldestVisibleMs > 0 && nowMs - group.oldestVisibleMs > 24LL * 60 * 60 * 1000;
        })) {
            entry.backlogNotice = true;
            q->notice(QStringLiteral("An extension has reports pending for more than 24 hours"), 12000);
        }
        if (initialized && !outboxClosing && !outboxClosed
            && !entry.pendingReportAppends.isEmpty() && !entry.reportAppendInFlight
            && scopedNowMs >= entry.nextReportAppendRetryMs) {
            dispatchNextReportAppend(id);
        }
        const bool work = reportWork(entry);
        if (work && eligible(entry) && !entry.managingReports) {
            const auto *row = currentConnection(entry);
            if (row && !entry.binding) entry.reportWakeAttempted = true;
            if (start(entry, row ? std::optional(row->status.ref) : std::nullopt)) deliver(id);
        }
        if (entry.process && entry.process->ready() && entry.process->idle() && !work
            && !entry.opening && !entry.managingReports
            && entry.totalPendingWrites() == 0 && entry.delivered.isEmpty() && entry.leases.isEmpty()
            && entry.pendingScoped.isEmpty() && !entry.libraryRead
            && (!entry.signIn || !entry.signIn->active())
            && std::ranges::none_of(catalogueRoutes, [&](const auto &route) {
                return route && route->extension == id;
            })
            && std::ranges::none_of(artwork, [&](const auto &job) { return job.done && job.session.extension == id; })
            && std::ranges::none_of(pendingTrackThumbs, [&](const auto &job) { return job.extensionId == id; })
            && (entry.activeWork == 0 || entry.activeUntil.hasExpired()) && nowMs - entry.idleSince >= timing.idleMs) {
            entry.idleStopping = true;
            entry.process->stop();
        }
    }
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
        failPendingScoped(entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension host is shutting down"));
        failIdleMediaRequests(entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension host is shutting down"));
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
                if (!entry.delivered.isEmpty() || !entry.process->idle()) drainBusy = true;
                if (reportWork(entry)
                    && entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                    && (!entry.manifest.status.granted.contains(QStringLiteral("connections")) || entry.binding)) {
                    drainBusy = true;
                }
            }
        }
        if (!drainBusy || now() >= shutdownDrainUntil) {
            beginShutdownStop();
        } else {
            return;
        }
    }
    const bool reportWritesDrained = std::ranges::none_of(entries, [](const auto &kv) {
        const auto &entry = kv.second;
        return entry.pendingWrites > 0 || entry.reportAppendInFlight || entry.hasDrainableReportAppends();
    });
    if (!outboxClosing && ((correlationsDrained && reportWritesDrained) || now() >= shutdownDeadline)) {
        outboxClosing = true;
        outbox.shutdown([this] { outboxClosed = true; storageHealthy = false; checkShutdown(); });
    }
    bool running = false;
    for (auto &[id, entry] : entries) {
        if (entry.process && entry.process->running()) running = true;
    }
    if (!shutdownExpired && now() >= shutdownDeadline) {
        shutdownExpired = true;
        q->notice(QStringLiteral("Extension shutdown exceeded its budget; retained reports will recover on restart"), 12000);
    }
    const bool hardTimeoutReached = shutdownExpired && outboxClosed && !running
        && now() >= shutdownDeadline + 2000;
    if ((outboxClosed && !running && secrets.idle() && artwork.isEmpty()
         && !libraryRead && approvalRunning == 0) || hardTimeoutReached) {
        finishShutdown(!shutdownExpired && correlationsDrained && shutdownStorageClean);
    }
}

ExtensionHost::Paths ExtensionHost::defaultPaths(const AppPaths::Profile &profile)
{
    Paths paths;
    const QString root = QString::fromStdString(profile.root);
    paths.profileRoot = root;
    paths.configRoot = QString::fromStdString(profile.config);
    paths.dataRoot = joinFsPath(QString::fromStdString(AppPaths::dataDir(profile, true)), QStringLiteral("extensions-data"));
    paths.stateRoot = joinFsPath(QString::fromStdString(AppPaths::stateDir(profile, true)), QStringLiteral("extensions"));
    paths.cacheRoot = joinFsPath(QString::fromStdString(AppPaths::cacheDir(profile, true)), QStringLiteral("extensions"));
    paths.outboxPath = joinFsPath(QString::fromStdString(AppPaths::stateDir(profile, true)), QStringLiteral("extensions.sqlite"));
    paths.manifestDirs.append(root.isEmpty()
        ? joinFsPath(QString::fromStdString(AppPaths::dataDir(profile, true)), QStringLiteral("extensions"))
        : joinFsPath(root, QStringLiteral("data/extensions")));
    if (root.isEmpty()) {
        const QString system = qEnvironmentVariable("XDG_DATA_DIRS", QStringLiteral("/usr/local/share:/usr/share"));
        for (const auto &dir : system.split(QLatin1Char(':'), Qt::SkipEmptyParts))
            paths.manifestDirs.append(joinFsPath(dir, QStringLiteral("muzaiten/extensions")));
    }
    paths.manifestDirs.append(qEnvironmentVariable("MUZAITEN_EXTENSIONS_PATH").split(QLatin1Char(':'), Qt::SkipEmptyParts));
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
    for (const auto &navigation : std::as_const(d->catalogue)) Impl::clearCatalogueOwnerHook(navigation.owner);
    for (const auto &job : std::as_const(d->artwork)) {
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
bool ExtensionHost::needsCompatibilityReleaseCheck(const QString &id, bool remoteChecksEnabled) const
{
    const auto *entry = d->find(id);
    return remoteChecksEnabled && entry && entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate;
}

QVector<ExtensionStatus> ExtensionHost::extensions() const
{
    return extensionStatuses({}, false);
}
QVector<ExtensionStatus> ExtensionHost::extensionStatuses(const QString &filter, bool inspectFiles) const
{
    QVector<ExtensionStatus> statuses;
    const bool hasSignInSlot = d->signInSlotAvailable();
    for (const auto &[id, entry] : d->entries) {
        if (!filter.isEmpty() && id != filter) continue;
        auto status = entry.manifest.status;
        const auto release = releaseRecordFor(d->releases, id);
        if (!release.empty() && entry.manifest.path == d->releases.manifest(id, release)) {
            status.releaseSource = u"managed"_s;
            const auto trust = jsonqt::qstr(release, "trust");
            if (trust == u"first-party" || trust == u"third-party") status.releaseTrust = trust;
            status.publisherFingerprint = jsonqt::qstr(release, "fingerprint");
            status.autoUpdateEligible = !status.publisherFingerprint.isEmpty() && !jsonqt::qstr(release, "repository").isEmpty()
                && (trust == u"first-party" || trust == u"third-party");
            status.autoUpdate = status.autoUpdateEligible && d->autoEnabled(id);
            status.autoUpdateReason = jsonqt::qstr(release, "auto_reason");
            status.reviewDigest = jsonqt::qstr(release, "review_digest");
            status.failedVersion = jsonqt::qstr(release, "failed_version");
            status.rollbackReason = jsonqt::qstr(release, "rollback_reason");
            const auto available = jsonqt::fieldObject(release, "available");
            status.remoteVersion = jsonqt::qstr(available, "version");
            status.releaseHold = jsonqt::qstr(available, "hold");
        }
        if ((status.state == ExtensionStatus::State::Ready || status.state == ExtensionStatus::State::NeedsAttention
             || status.state == ExtensionStatus::State::Stopped) && (!entry.accountErrors.isEmpty()
             || std::ranges::any_of(status.readiness, [](const auto &r) { return r.state == ExtensionReadiness::State::NeedsSignIn; }))) {
            status.state = ExtensionStatus::State::NeedsSignIn;
            if (!entry.accountErrors.isEmpty()) status.lastError = entry.accountErrors.first();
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
        const bool hasStoredFingerprint = !entry.approval.fingerprint.isEmpty()
            || (connRow && !connRow->fingerprint.isEmpty());
        const auto disk = inspectFiles && hasStoredFingerprint
            && (entry.manifest.valid || status.state == ExtensionStatus::State::NeedsUpdate)
            ? ExtensionManifestReader::read(entry.manifest.path) : entry.manifest;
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
            status.message = u"Managed files changed. Install a verified release again."_s;
        }
        const bool approvalDiffers = !entry.approval.fingerprint.isEmpty()
            && entry.approval.fingerprint != disk.fingerprint;
        const bool connectionDiffers = connRow && !connRow->fingerprint.isEmpty()
            && connRow->fingerprint != disk.fingerprint;
        status.updateAvailable = disk.valid && disk.status.id == id && !disk.fingerprint.isEmpty()
            && (approvalDiffers || connectionDiffers);
        if (status.updateAvailable) {
            if (status.state == ExtensionStatus::State::NeedsUpdate
                || status.state == ExtensionStatus::State::Disabled) {
                status.state = ExtensionStatus::State::NeedsApproval;
                status.lastError.clear();
                status.missingRequirements.clear();
            }
            if (status.message.isEmpty()) {
                status.message = u"Local extension files changed since approval. Approve changes to keep your saved account."_s;
            }
            status.version = disk.status.version;
            status.currentFingerprint = disk.fingerprint;
            status.capabilities = disk.status.capabilities;
            status.availableOptional = disk.status.availableOptional;
            status.optionalCapabilities = disk.status.optionalCapabilities;
            if (!entry.approval.requested.empty())
                status.capabilitiesChanged = requestedCapabilities(status) != entry.approval.requested;
            for (const auto &cap : status.availableOptional) {
                if (entry.approval.capabilities.contains(cap)) status.previousOptionalGrants.append(cap);
            }
            auto previous = entry.approval.capabilities;
            previous.append(jsonqt::qstrList(entry.approval.requested, "optional"));
            for (const auto &cap : status.capabilities) {
                if (!entry.approval.capabilities.contains(cap) && !status.addedCapabilities.contains(cap))
                    status.addedCapabilities.append(cap);
            }
            for (const auto &cap : status.availableOptional) {
                if (!previous.contains(cap) && !status.addedCapabilities.contains(cap))
                    status.addedCapabilities.append(cap);
            }
            status.hasMigratableSession = connRow != nullptr
                && (entry.approval.fingerprint.isEmpty() || connRow->fingerprint == entry.approval.fingerprint)
                && !connRow->status.retired && !connRow->removed;
        }
        if (extensionCanInvokeActions(status.state) && !status.granted.contains(QStringLiteral("actions"))) status.actions.clear();
        for (const auto &row : entry.connections) {
            if (row.status.retired) {
                status.cleanupPending += row.credentials.size();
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
            status.connections.append(std::move(connection));
        }
        statuses.append(std::move(status));
    }
    return statuses;
}
std::shared_ptr<const ServiceRoutingTable> ExtensionHost::serviceRouting() const
{
    return d && d->routingTable ? d->routingTable : ServiceRoutingTable::empty();
}
ExtensionHost::ExtensionSettingsResult ExtensionHost::extensionSettings(const QString &id) const
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be inspected"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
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
ExtensionHost::ExtensionSettingsResult ExtensionHost::setExtensionSettings(const QString &id, const Json &values)
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be changed"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
    }
    const auto validated = ExtensionSettings::validateUpdate(entry->manifest.status.settings, values);
    if (!validated) {
        return {false, QStringLiteral("invalid-request"), validated.error(), {}};
    }
    const Json existingStored = ExtensionSettings::loadStoredValues(d->settingsRoot, id);
    const Json beforeEffective = ExtensionSettings::effectiveValues(entry->manifest.status.settings, existingStored);
    Json afterEffective = beforeEffective;
    if (!validated->empty()) {
        const Json merged = ExtensionSettings::mergeStoredValues(entry->manifest.status.settings, existingStored, *validated);
        QString saveError;
        if (!ExtensionSettings::saveStoredValues(d->settingsRoot, id, merged, &saveError)) {
            return {false, QStringLiteral("storage-error"),
                    saveError.isEmpty() ? QStringLiteral("Cannot save extension settings") : saveError, {}};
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
ExtensionHost::ExtensionSettingsResult ExtensionHost::resetExtensionSettings(const QString &id)
{
    if (d->shuttingDown) {
        return {false, QStringLiteral("unavailable"), QStringLiteral("Extension host is shutting down"), {}};
    }
    if (!ExtensionSettings::isValidExtensionId(id)) {
        return {false, QStringLiteral("invalid-request"), QStringLiteral("Invalid extension identifier"), {}};
    }
    const auto *entry = d->find(id);
    if (!entry) {
        return {false, QStringLiteral("not-found"), QStringLiteral("Extension not found"), {}};
    }
    if (!entry->manifest.valid) {
        if (entry->manifest.status.state == ExtensionStatus::State::NeedsUpdate) {
            return {false, QStringLiteral("needs-update"),
                    QStringLiteral("Extension requires a host update before settings can be reset"), {}};
        }
        return {false, QStringLiteral("invalid-manifest"), QStringLiteral("Extension manifest is invalid"), {}};
    }
    const Json beforeEffective = d->effectiveSettingsFor(*entry);
    QString resetError;
    if (!ExtensionSettings::resetStoredValues(d->settingsRoot, id, &resetError)) {
        return {false, QStringLiteral("storage-error"),
                resetError.isEmpty() ? QStringLiteral("Cannot reset extension settings") : resetError, {}};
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
bool ExtensionHost::setServiceRoute(const QString &service, const QString &extensionId)
{
    d->error.clear();
    if (d->shuttingDown) {
        d->error = QStringLiteral("Extension host is shutting down");
        return false;
    }
    const QString trimmedService = service.trimmed();
    const QString trimmedExt = extensionId.trimmed();
    if (!isValidServiceToken(trimmedService)) {
        d->error = QStringLiteral("Invalid service token");
        return false;
    }
    const std::string key = ServiceRoutingTable::settingPrefix + trimmedService.toStdString();
    if (trimmedExt.isEmpty()) {
        if (!d->settings.removeSetting(key)) {
            d->error = QStringLiteral("Cannot clear service route setting");
            return false;
        }
    } else {
        if (!isValidExtensionIdToken(trimmedExt)) {
            d->error = QStringLiteral("Invalid extension identifier");
            return false;
        }
        if (!d->settings.setSetting(key, trimmedExt.toStdString())) {
            d->error = QStringLiteral("Cannot save service route setting");
            return false;
        }
    }
    d->refreshServiceRouting(true);
    return true;
}
QString ExtensionHost::lastError() const { return d->error; }
ExtensionSecrets &ExtensionHost::nativeSecrets() { return d->secrets; }
ExtensionSecretStatus ExtensionHost::secretStatus() const { return d->secrets.status(); }
bool ExtensionHost::selectSecretBackend(ExtensionSecretBackend backend)
{
    if (d->shuttingDown) return false;
    if (d->secrets.status().backend == backend) return true;
    if (!d->settings.setSetting(secretBackendSetting.toStdString(), extensionSecretBackendName(backend))) return false;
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
void ExtensionHost::transferSecrets(const QString &id, const ExtensionConnectionRef &connection,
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
    for (const QString &n : names) namesStd.push_back(n.toStdString());
    const auto active = [permit = entry->secretBinding, cancelPermit] { return *permit && *cancelPermit; };
    d->recordCredentials(*row, names, destination,
        [this, id = id.toStdString(), fp = row->credentialFingerprint.toStdString(),
         connId = connection.id.toStdString(), namesStd = std::move(namesStd), source, destination,
         removeVaultSource, active, selection = d->backendRevision,
         reply = std::move(reply)](bool ok) mutable {
            if (!ok || !active() || selection != d->backendRevision) { reply({ExtensionSecrets::Result::Cancelled, {}}); return; }
            d->secrets.transfer(id, fp, connId, namesStd, source, destination, removeVaultSource, active, std::move(reply));
        });
}
bool ExtensionHost::setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog,
                               const QStringList &optionalGrants)
{
    return setEnabledForFingerprint(id, enabled, acknowledgeBacklog, optionalGrants, {});
}
bool ExtensionHost::setEnabledForFingerprint(const QString &id, bool enabled, bool acknowledgeBacklog,
                                              const QStringList &optionalGrants, const QByteArray &updateFingerprint,
                                              bool deferStart)
{
    d->error.clear();
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { d->error = QStringLiteral("Extension is unavailable"); return false; }
    if (!d->initialized || !d->backlogsLoaded) { d->error = QStringLiteral("Extension report storage is not ready"); return false; }
    if (entry->updating || entry->checkingLaunch) { d->error = QStringLiteral("An extension update is in progress"); return false; }
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->totalPendingWrites() > 0 || !entry->delivered.isEmpty()) && !acknowledgeBacklog) {
        d->error = QStringLiteral("Disabling retains pending reports; acknowledge the backlog explicitly"); return false;
    }
    if (enabled) {
        auto current = ExtensionManifestReader::read(entry->manifest.path);
        if (d->recordIncompatibility(*entry, current)) { d->error = current.status.compatibilityMessage(); return false; }
        const auto release = releaseRecordFor(d->releases, id);
        if (!release.empty() && entry->manifest.path == d->releases.manifest(id, release)
            && (jsonqt::qstr(release, "approved_files").toLatin1() != current.fingerprint
                || !d->releases.verifyManagedFiles(id, release))) {
            d->error = u"Managed files changed. Install a verified release again."_s;
            return false;
        }
        if (!current.valid || current.status.id != id) { d->error = QStringLiteral("Extension manifest or executable is invalid"); return false; }
        if (entry->manifest.status.message == QStringLiteral("Duplicate extension identifier")) {
            d->error = QStringLiteral("Duplicate extension identifier"); return false;
        }
        if (!updateFingerprint.isEmpty() && current.fingerprint != updateFingerprint) {
            d->error = QStringLiteral("Extension files changed during update approval");
            return false;
        }
        const auto *row = Impl::currentConnection(*entry);
        if ((!entry->approval.fingerprint.isEmpty() && entry->approval.fingerprint != current.fingerprint
             && updateFingerprint != current.fingerprint) || (row && row->fingerprint != current.fingerprint)) {
            d->error = QStringLiteral("Local extension files changed since approval. Use Approve changes in Manage extensions (or run muzaiten extensions update %1) to keep your saved account.").arg(id);
            return false;
        }
        Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
        if (entry->approval.fingerprint == current.fingerprint)
            for (const auto &cap : current.status.availableOptional)
                if (entry->approval.capabilities.contains(cap)) approval.capabilities.append(cap);
        for (const auto &cap : optionalGrants) {
            if (!current.status.availableOptional.contains(cap)) {
                d->error = QStringLiteral("Optional capability is unavailable for this extension"); return false;
            }
            if (!approval.capabilities.contains(cap)) approval.capabilities.append(cap);
        }
        current.status.granted = grantFor(current, approval);
        if (entry->enabled && !entry->blocked && !entry->approval.legacy
            && entry->manifest.status.state != ExtensionStatus::State::NeedsApproval
            && current.fingerprint == entry->approval.fingerprint && current.status.granted == entry->manifest.status.granted) return true;
        if (!saveApproval(d->settings, id, approval)) {
            d->error = QStringLiteral("Cannot save extension approval"); return false;
        }
        d->invalidateCatalogue(*entry, u"capability_denied"_s);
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
        d->replaceProcess(*entry, QStringLiteral("Extension restarted after approval change"));
        d->clearBinding(*entry, QStringLiteral("connection_replaced"));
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
            d->error = QStringLiteral("Cannot save extension disablement"); return false;
        }
        const auto activeLeases = entry->leases.values();
        const bool hadLeaseGrant = entry->manifest.status.granted.contains(QStringLiteral("lease"));
        const bool processReadyForRelease = hadLeaseGrant && !activeLeases.isEmpty()
            && entry->process && entry->process->ready();
        // Send best-effort lease releases while the helper is still ready before revoking grants.
        if (processReadyForRelease) {
            for (const auto &lease : activeLeases) d->sendLeaseRelease(*entry, lease);
        }
        // Cancel every queued consumer for this extension.
        d->failPendingScoped(*entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension was disabled"));
        d->failIdleMediaRequests(*entry, QStringLiteral("extension_unavailable"), QStringLiteral("Extension was disabled"));
        d->failPendingTrackThumbs(id);
        entry->artworkRoot.reset();
        for (const auto reqId : d->requests.keys()) {
            if (d->requests.value(reqId) == id) d->cancel(reqId);
        }
        d->invalidateCatalogue(*entry, u"capability_denied"_s);
        d->clearCheckedProvenance(*entry);
        entry->approval = std::move(approval);
        entry->enabled = false;
        entry->manifest.status.granted.clear();
        entry->manifest.status.readiness.clear();
        d->invalidateSignIn(*entry);
        const bool clearWillNotify = entry->binding.has_value() || !entry->leases.isEmpty();
        d->clearBinding(*entry, QStringLiteral("extension_disabled"));
        if (!clearWillNotify) d->invalidateLeases(*entry, {}, QStringLiteral("extension_disabled"));
        if (entry->manifest.status.state != ExtensionStatus::State::NeedsUpdate)
            entry->manifest.status.state = ExtensionStatus::State::Disabled;
        if (entry->process) {
            if (processReadyForRelease) {
                if (entry->disableStopTimer) {
                    entry->disableStopTimer->stop();
                    entry->disableStopTimer.reset();
                }
                const quint64 gen = entry->generation;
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
            notice(QStringLiteral("Extension disabled; pending reports are retained"), 12000);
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

Json ExtensionHost::setAutoUpdate(const QString &id, bool enabled)
{
    const auto statuses = extensionStatuses(id, false);
    if (id.isEmpty() || statuses.size() != 1) return failure(u"Unknown extension"_s);
    const auto &status = statuses.first();
    if (status.releaseSource != u"managed") return failure(u"Extension is locally managed"_s);
    if (!status.autoUpdateEligible) return failure(u"Auto-update requires a signed update channel"_s);
    if (!d->settings.setSetting("extensions/auto-update/" + id.toStdString(), enabled ? "1" : "0"))
        return failure(u"Could not save the auto-update setting"_s);
    if (enabled && onlineReleaseChecks()) d->pendingChecks.insert(id);
    else {
        d->pendingChecks.remove(id);
        d->pendingUpdates.remove(id);
    }
    extensionsChanged();
    return Json{{"ok", true}, {"id", jsonqt::jstr(id)}, {"auto_update", enabled}};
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

void ExtensionHost::releaseCommand(const QString &operation, Json args, std::function<void(Json)> done)
{
    const bool remote = operation != u"install";
    const Json *adoptVal = jsonqt::findField(args, "adopt_local");
    const Json *offlineVal = jsonqt::findField(args, "allow_offline_activation");
    if ((adoptVal && !adoptVal->is_boolean()) || (offlineVal && !offlineVal->is_boolean()))
        return done(failure(u"Invalid extension release option"_s));
    const bool adoptLocal = jsonqt::boolField(args, "adopt_local", false);
    const bool allowOfflineActivation = operation != u"automatic"_s && jsonqt::boolField(args, "allow_offline_activation", false);
    if (adoptLocal && remote)
        return done(failure(u"--adopt-local is only supported for local installs"_s));
    if (remote && !onlineReleaseChecks()) return done(failure(u"Online extension checks are off"_s));
    if (d->releaseBusy || d->shuttingDown) return done(failure(u"Extension release manager is busy"_s));
    if (operation != u"check" && (!d->initialized || !d->backlogsLoaded))
        return done(failure(u"Extension report storage is not ready"_s));
    if (operation == u"download" && jsonqt::qstr(args, "id").isEmpty())
        return done(failure(u"Select an extension to update"_s));
    QStringList ids, local;
    const auto selected = jsonqt::qstr(args, "id");
    for (const auto &[id, entry] : d->entries) {
        const auto record = releaseRecordFor(d->releases, id);
        const bool managed = !record.empty() && (entry.manifest.valid || entry.manifest.status.state == ExtensionStatus::State::NeedsUpdate)
            && entry.manifest.path == d->releases.manifest(id, record);
        if (!managed) {
            if (!adoptLocal || fsPathExists(entry.manifest.path))
                local.append(id);
        }
        if (!remote || (!selected.isEmpty() && selected != id)) continue;
        if (record.contains("probation") || record.contains("restore_approval")) {
            if (id == selected) return done(failure(u"Extension activation in progress"_s));
            continue;
        }
        if (!managed || jsonqt::qstr(record, "trust") == u"unsigned" || jsonqt::qstr(record, "repository").isEmpty()) {
            if (id == selected) return done(failure(managed ? u"Release needs a signed update channel"_s : u"Extension is locally managed"_s));
            continue;
        }
        ids.append(id);
    }
    if (remote && !selected.isEmpty() && ids.isEmpty()) return done(failure(u"Unknown extension"_s));
    if (operation == u"install") ids.append(QString());
    d->releaseBusy = true;
    // Advance asynchronously so one check covers every eligible publisher even when one is unavailable.
    auto next = std::make_shared<std::function<void()>>();
    const std::weak_ptr<std::function<void()>> weak = next;
    *next = [this, operation, args, adoptLocal, allowOfflineActivation, ids, local, weak, done, errors = QStringList{}]() mutable {
        if (ids.isEmpty() || d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())) {
            d->releaseBusy = false;
            d->scheduleAutoUpdate();
            if (!errors.isEmpty()) return done(failure(errors.join(u"\n"_s)));
            return done(handleIpc(u"extensions-status"_s, args));
        }
        const auto id = ids.takeFirst();
        if (operation == u"check") {
            d->pendingChecks.remove(id);
            if (needsCompatibilityReleaseCheck(id, d->autoEnabled(id))) d->incompatibleChecked.insert(id);
        }
        Json choices = args.is_object() ? args : Json::object();
        choices["id"] = jsonqt::jstr(id);
        const auto continuation = weak.lock();
        const bool automatic = operation == u"automatic";
        d->releases.prepare(d->alive.token(), automatic ? u"download"_s : operation, choices, local,
            [this, id, choices, automatic, operation, adoptLocal, allowOfflineActivation, continuation, &errors, done](Json result) {
                const auto failed = [&](QString message) {
                    errors.append(std::move(message));
                    (*continuation)();
                };
                const auto staged = jsonqt::fieldObject(result, "record");
                const auto ext = jsonqt::qstr(result, "id");
                const auto path = d->releases.manifest(ext, staged);
                const auto cleanupStaged = [this, ext, staged, path] {
                    if (path.isEmpty()) return;
                    const auto active = releaseRecordFor(d->releases, ext);
                    if (jsonqt::fieldValue(active, "directory") != jsonqt::fieldValue(staged, "directory")
                        && jsonqt::fieldValue(active, "previous") != jsonqt::fieldValue(staged, "directory")) {
                        std::error_code rmEc;
                        std::filesystem::remove_all(std::filesystem::path(path.toStdString()).parent_path(), rmEc);
                    }
                };
                auto discardInactive = muzaiten::native::makeScopeGuard(cleanupStaged);
                if (d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                    || (automatic && !d->autoEnabled(id)))
                    return failed(u"Release operation canceled"_s);
                if (jsonqt::hasField(result, "error")) {
                    const auto reason = jsonqt::qstr(result, "error");
                    if (operation != u"install" && d->autoEnabled(id)) {
                        auto prior = releaseRecordFor(d->releases, id);
                        prior.erase("review_digest");
                        prior["auto_reason"] = jsonqt::jstr(reason.left(512));
                        d->releases.save(id, prior);
                        extensionsChanged();
                    }
                    return failed(reason);
                }
                auto record = releaseRecordFor(d->releases, ext);
                if (jsonqt::hasField(result, "observed")) {
                    const auto observed = jsonqt::fieldObject(result, "observed");
                    for (auto it = observed.begin(); it != observed.end(); ++it) record[it.key()] = it.value();
                    record.erase("auto_reason");
                    record.erase("review_digest");
                    const auto available = jsonqt::fieldObject(record, "available");
                    const auto version = jsonqt::qstr(available, "version");
                    if (operation == u"check" && d->autoEnabled(ext) && !version.isEmpty()
                        && jsonqt::qstr(available, "hold").isEmpty() && version != jsonqt::qstr(record, "failed_version")) {
                        d->pendingUpdates.insert(ext);
                        if (auto *e = d->find(ext); e && d->mediaBusy(*e))
                            record["auto_reason"] = "Deferred until playback is idle";
                    } else d->pendingUpdates.remove(ext);
                    if (!d->releases.save(ext, record)) return failed(u"Could not save the release observation"_s);
                    extensionsChanged();
                    if (jsonqt::hasField(result, "hold")) return failed(jsonqt::qstr(result, "hold"));
                    return (*continuation)();
                }
                const auto prior = record;
                if ((automatic && jsonqt::fieldValue(staged, "installed_digest") != jsonqt::fieldValue(prior, "highest_digest"))
                    || (choices.contains("expected_digest") && jsonqt::fieldValue(staged, "installed_digest") != jsonqt::fieldValue(choices, "expected_digest")))
                    return failed(u"Release changed. Check for updates again."_s);
                auto *entry = d->find(ext);
                if (prior.contains("probation") || prior.contains("restore_approval"))
                    return failed(u"Extension activation in progress"_s);
                if (path.isEmpty() || !d->releases.verifyManagedFiles(ext, staged))
                    return failed(u"Invalid staged extension files"_s);
                record = staged;
                auto manifest = ExtensionManifestReader::read(path);
                if (adoptLocal) {
                    if (!prior.empty())
                        return failed(u"Extension is already managed"_s);
                    if (d->hasLocalManifestOnDisk(ext))
                        return failed(u"Remove the local extension manifest before adopting a managed release"_s);
                    if (d->settings.setting(approvalKey(ext).toStdString()).empty())
                        return failed(u"No local approval found to adopt"_s);
                } else if (automatic) {
                    QString hold, reviewDigest;
                    if (!entry || !entry->approval.enabled || entry->approval.fingerprint.isEmpty()
                        || entry->approval.fingerprint != jsonqt::qstr(prior, "approved_files").toLatin1())
                        hold = u"Explicit extension approval required"_s;
                    else if (jsonqt::fieldValue(prior, "fingerprint") != jsonqt::fieldValue(record, "fingerprint")
                             || jsonqt::fieldValue(prior, "trust") != jsonqt::fieldValue(record, "trust"))
                        hold = u"Publisher key changed. Confirm the new fingerprint explicitly."_s;
                    else if (jsonqt::fieldValue(prior, "failed_version") == jsonqt::fieldValue(record, "version"))
                        hold = u"Previous automatic activation failed"_s;
                    else if (manifest.status.state == ExtensionStatus::State::NeedsUpdate)
                        hold = manifest.status.compatibilityMessage();
                    else if (!manifest.valid) hold = u"Invalid staged extension manifest"_s;
                    else {
                        auto added = manifest.status.capabilities + manifest.status.optionalCapabilities;
                        for (const auto &granted : entry->approval.capabilities) added.removeAll(granted);
                        if (!added.isEmpty()) {
                            hold = u"Approve new capabilities: "_s + added.join(u", "_s);
                            reviewDigest = jsonqt::qstr(record, "installed_digest");
                        } else if (d->mediaBusy(*entry) || entry->opening || entry->removing || entry->updating) {
                            d->pendingUpdates.insert(ext);
                            hold = u"Deferred until the extension is idle"_s;
                        }
                    }
                    if (!hold.isEmpty()) {
                        auto observation = prior;
                        observation["auto_reason"] = jsonqt::jstr(hold);
                        if (!reviewDigest.isEmpty()) observation["review_digest"] = jsonqt::jstr(reviewDigest);
                        if (!d->releases.save(ext, observation)) return failed(u"Could not save the automatic update hold"_s);
                        extensionsChanged();
                        return (*continuation)();
                    }
                }
                if (path.isEmpty() || !manifest.valid || manifest.status.id != ext
                    || manifest.status.version != jsonqt::qstr(record, "version"))
                    return failed(u"Invalid staged extension manifest"_s);
                if (!adoptLocal && (!entry || (prior.empty() && entry->manifest.path.isEmpty()))
                    && !d->settings.setting(approvalKey(ext).toStdString()).empty())
                    return failed(u"Extension ID already has a locally managed approval. Remove the local manifest and pass --adopt-local to migrate."_s);
                if (entry && (entry->updating || entry->opening || entry->removing))
                    return failed(u"Extension approval or connection is changing"_s);
                record["approved_files"] = jsonqt::jstr(manifest.fingerprint);
                const auto trust = jsonqt::qstr(record, "trust");
                Json receipt = {{"ok", true}, {"accepted", true}, {"id", jsonqt::jstr(ext)}, {"source", "managed"},
                    {"version", jsonqt::fieldValue(record, "version")},
                    {"trust", jsonqt::jstr(trust == u"unsigned" ? u"Unverified"_s : trust)}};

                bool shouldActivate = false;
                bool adoptingEnabled = false;
                QString priorApprovalRaw;
                Approval adoptedApproval;

                if (adoptLocal) {
                    priorApprovalRaw = QString::fromStdString(d->settings.setting(approvalKey(ext).toStdString()));
                    adoptedApproval = readApproval(priorApprovalRaw);
                    QStringList added;
                    if (adoptedApproval.enabled) {
                        added = manifest.status.capabilities + manifest.status.optionalCapabilities;
                        if (!adoptedApproval.legacy) {
                            for (const auto &granted : adoptedApproval.capabilities) added.removeAll(granted);
                        }
                    }
                    if (!adoptedApproval.enabled || adoptedApproval.fingerprint.isEmpty() || !added.isEmpty()) {
                        if (!added.isEmpty()) {
                            record["auto_reason"] = jsonqt::jstr(u"Approve new capabilities: "_s + added.join(u", "_s));
                            copyField(record, "review_digest", record, "installed_digest");
                        }
                        if (!d->releases.save(ext, record))
                            return failed(u"Could not activate the verified release"_s);
                        if (!entry) entry = &d->entries[ext];
                        if (entry->process) d->replaceProcess(*entry, u"Local extension replaced by managed release"_s);
                        const auto backlog = entry->manifest.status.outboxBacklog;
                        const auto oldest = entry->manifest.status.oldestUnackedMs;
                        entry->approval = adoptedApproval;
                        entry->enabled = false;
                        entry->manifest = std::move(manifest);
                        entry->manifest.status.outboxBacklog = backlog;
                        entry->manifest.status.oldestUnackedMs = oldest;
                        if (!added.isEmpty()) {
                            entry->manifest.status.state = ExtensionStatus::State::NeedsApproval;
                            entry->manifest.status.message = u"Approve new capabilities: "_s + added.join(u", "_s);
                            receipt["review_required"] = true;
                            receipt["added_capabilities"] = jsonqt::toJsonStringArray(added);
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
                } else if (entry && entry->approval.enabled && !entry->approval.fingerprint.isEmpty()
                           && !prior.empty()
                           && entry->approval.fingerprint == jsonqt::qstr(prior, "approved_files").toLatin1()) {
                    shouldActivate = true;
                    priorApprovalRaw = QString::fromStdString(d->settings.setting(approvalKey(ext).toStdString()));
                }

                if (!shouldActivate) {
                    if (!d->releases.save(ext, record))
                        return failed(u"Could not activate the verified release"_s);
                    if (!entry) entry = &d->entries[ext];
                    const auto backlog = entry->manifest.status.outboxBacklog;
                    const auto oldest = entry->manifest.status.oldestUnackedMs;
                    entry->manifest = std::move(manifest);
                    entry->manifest.status.outboxBacklog = backlog;
                    entry->manifest.status.oldestUnackedMs = oldest;
                    if (entry->approval.enabled && !entry->approval.fingerprint.isEmpty()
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
                    if (d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                        || (automatic && !d->autoEnabled(id))) {
                        cleanupStaged();
                        errors.append(u"Release operation canceled"_s);
                        (*continuation)();
                        return;
                    }
                    if (releaseRecordFor(d->releases, ext) != prior) {
                        cleanupStaged();
                        errors.append(u"Extension release changed during activation check"_s);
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
                        errors.append(u"Extension approval or connection is changing"_s);
                        (*continuation)();
                        return;
                    }
                    if (adoptingEnabled) {
                        record["probation"] = Json{{"adopt_local", true}, {"approval", jsonqt::jstr(priorApprovalRaw)}};
                        record["migrate_from"] = jsonqt::jstr(adoptedApproval.fingerprint);
                    } else {
                        record["probation"] = Json{{"record", prior}, {"approval", jsonqt::jstr(priorApprovalRaw)}};
                        if (currentEntry && currentEntry->approval.enabled && !currentEntry->approval.fingerprint.isEmpty())
                            record["migrate_from"] = jsonqt::jstr(currentEntry->approval.fingerprint);
                    }
                    const muzaiten::native::Deadline launchDeadline(d->timing.launchProbationMs);
                    if (!d->releases.save(ext, record)) {
                        if (releaseRecordFor(d->releases, ext) == record)
                            d->rollbackRelease(ext, u"activation_failed"_s);
                        else
                            cleanupStaged();
                        errors.append(u"Could not activate the verified release"_s);
                        (*continuation)();
                        return;
                    }
                    if (!currentEntry) currentEntry = &d->entries[ext];
                    if (currentEntry->manifest.status.id.isEmpty()) currentEntry->manifest.status.id = ext;
                    if (currentEntry->manifest.status.name.isEmpty())
                        currentEntry->manifest.status.name = manifest.status.name;
                    if (adoptingEnabled) {
                        currentEntry->approval = adoptedApproval;
                        currentEntry->manifest.status.message.clear();
                    }
                    // Approval re-reads the verified candidate and rebinds the active account in the outbox transaction.
                    currentEntry->manifest.path = path;
                    approveUpdateInternal(ext, {}, true, [this, ext, automatic, launchDeadline, done, receipt](bool ok, QString reason) {
                        if (d->shuttingDown) {
                            d->releaseBusy = false;
                            done(failure(u"Release operation canceled"_s));
                            return;
                        }
                        if (automatic) {
                            if (ok) d->checkLaunch(ext, launchDeadline);
                            else d->rollbackRelease(ext, u"approval_failed"_s);
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            done(ok ? receipt : failure(reason));
                            return;
                        }
                        if (!ok) {
                            d->pendingLaunchCompletions.insert(ext, [this, done, reason](bool, QString) {
                                d->releaseBusy = false;
                                d->scheduleAutoUpdate();
                                done(failure(reason));
                            });
                            d->rollbackRelease(ext, u"approval_failed"_s);
                            return;
                        }
                        d->pendingLaunchCompletions.insert(ext, [this, done, receipt](bool launchOk, QString launchCode) {
                            d->releaseBusy = false;
                            d->scheduleAutoUpdate();
                            if (launchOk) {
                                done(receipt);
                            } else if (launchCode == u"canceled"_s) {
                                done(failure(u"Release operation canceled"_s));
                            } else {
                                done(failure(u"Extension update rolled back ("_s + launchCode + u")"_s));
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
                d->activationCheckIsRemote = (operation != u"install"_s);
                const QString stagedExecutable = manifest.status.executable;
                const ExtensionActivationCheck checkSpec = manifest.activationCheck;
                d->activationCheck->start(stagedExecutable, checkSpec, d->timing.activationCheckTimeoutOverrideMs,
                    [this, id, ext, operation, automatic, allowOfflineActivation, prior, staged,
                     cleanupStaged, activateStaged = std::move(activateStaged), continuation, &errors]
                    (ExtensionActivationCheckResult checkResult) mutable {
                        d->activationCheckIsRemote = false;
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Canceled
                            || d->shuttingDown || (operation != u"install" && !onlineReleaseChecks())
                            || (automatic && !d->autoEnabled(id))) {
                            cleanupStaged();
                            errors.append(u"Release operation canceled"_s);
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
                                deferred["auto_reason"] = jsonqt::jstr(deferredSelfCheckReasonText(checkResult.reason));
                                deferred.erase("review_digest");
                                d->releases.save(ext, deferred);
                                extensionsChanged();
                            }
                            if (!automatic) {
                                errors.append(u"Offline: activation self-check deferred ("_s
                                              + checkResult.reason + u")"_s);
                            }
                            (*continuation)();
                            return;
                        }
                        if (checkResult.outcome == ExtensionActivationCheckResult::Outcome::Failed) {
                            cleanupStaged();
                            const QString rollbackCode = checkResult.rollbackReason.isEmpty()
                                ? u"self_check_failed"_s : checkResult.rollbackReason;
                            if (!prior.empty()) {
                                auto rejected = prior;
                                copyField(rejected, "highest", staged, "highest");
                                copyField(rejected, "highest_digest", staged, "highest_digest");
                                copyField(rejected, "failed_version", staged, "version");
                                rejected["rollback_reason"] = jsonqt::jstr(rollbackCode);
                                rejected["available"] = Json::object();
                                rejected.erase("auto_reason");
                                rejected.erase("review_digest");
                                rejected.erase("migrate_from");
                                d->releases.save(ext, rejected);
                                extensionsChanged();
                            }
                            if (!automatic) {
                                errors.append(u"Activation self-check failed ("_s + rollbackCode + u")"_s);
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

void ExtensionHost::approveUpdate(const QString &id, const QStringList &optionalGrants,
                                  std::function<void(bool, QString)> done)
{
    approveUpdateInternal(id, optionalGrants, false, std::move(done));
}

void ExtensionHost::approveUpdateInternal(const QString &id, const QStringList &optionalGrants,
                                          bool deferStart, std::function<void(bool, QString)> done)
{
    const auto finish = [done = std::move(done)](bool ok, QString message) {
        if (done) done(ok, std::move(message));
    };
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { finish(false, QStringLiteral("Extension is unavailable")); return; }
    if (!d->initialized || !d->backlogsLoaded) { finish(false, QStringLiteral("Extension report storage is not ready")); return; }
    if (entry->updating) { finish(false, QStringLiteral("An update for this extension is already in progress")); return; }

    auto current = ExtensionManifestReader::read(entry->manifest.path);
    if (d->recordIncompatibility(*entry, current)) { finish(false, current.status.compatibilityMessage()); return; }
    const auto release = releaseRecordFor(d->releases, id);
    if (!release.empty() && entry->manifest.path == d->releases.manifest(id, release)
        && (jsonqt::qstr(release, "approved_files").toLatin1() != current.fingerprint
            || !d->releases.verifyManagedFiles(id, release))) {
        finish(false, u"Managed files changed. Install a verified release again."_s);
        return;
    }
    if (!current.valid || current.status.id != id) {
        finish(false, QStringLiteral("Extension manifest or executable is invalid"));
        return;
    }
    if (entry->manifest.status.message == QStringLiteral("Duplicate extension identifier")) {
        finish(false, QStringLiteral("Duplicate extension identifier"));
        return;
    }

    Approval approval{current.fingerprint, current.status.capabilities, true, false, current.status.version, requestedCapabilities(current.status)};
    for (const auto &cap : current.status.availableOptional)
        if (entry->approval.capabilities.contains(cap)) approval.capabilities.append(cap);
    for (const auto &cap : optionalGrants) {
        if (!current.status.availableOptional.contains(cap)) {
            finish(false, QStringLiteral("Optional capability is unavailable for this extension"));
            return;
        }
        if (!approval.capabilities.contains(cap)) approval.capabilities.append(cap);
    }
    current.status.granted = grantFor(current, approval);

    const auto *row = Impl::currentConnection(*entry);
    QByteArray oldFingerprint = entry->approval.fingerprint;
    if (oldFingerprint.isEmpty() && row && !row->fingerprint.isEmpty() && row->fingerprint != current.fingerprint) {
        oldFingerprint = row->fingerprint;
    }
    if (oldFingerprint.isEmpty() || oldFingerprint == current.fingerprint) {
        finish(false, QStringLiteral("No pending extension update"));
        return;
    }
    if (entry->opening || entry->removing) {
        finish(false, QStringLiteral("The account connection is changing"));
        return;
    }
    if (!row || row->fingerprint == current.fingerprint) {
        QStringList retained;
        for (const auto &cap : current.status.availableOptional)
            if (approval.capabilities.contains(cap)) retained.append(cap);
        const bool ok = setEnabledForFingerprint(id, true, false, retained, current.fingerprint, deferStart);
        if (ok && !release.empty()
            && jsonqt::fieldValue(release, "review_digest") == jsonqt::fieldValue(release, "installed_digest")
            && !release.contains("probation")) {
            auto cleaned = release;
            cleaned.erase("review_digest");
            cleaned.erase("auto_reason");
            d->releases.save(id, cleaned);
            extensionsChanged();
        }
        finish(ok, ok ? QString() : d->error);
        return;
    }
    if (row->fingerprint != oldFingerprint) {
        finish(false, QStringLiteral("Saved connection does not match the approved extension"));
        return;
    }
    const ExtensionConnectionRef oldRef = row->status.ref;
    const QByteArray newFingerprint = current.fingerprint;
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
        (QVector<ExtensionStoredConnection> rows, QString code) mutable {
            auto *e = d->find(id);
            if (!e || d->shuttingDown) { finish(false, QStringLiteral("Extension is unavailable")); return; }
            e->updating = false;
            if (!code.isEmpty()) {
                finish(false, QStringLiteral("Could not carry over saved session (%1)").arg(code));
                return;
            }
            e->connections = std::move(rows);
            if (!saveApproval(d->settings, id, approval)) {
                finish(false, QStringLiteral("Cannot save extension approval"));
                return;
            }
            d->invalidateCatalogue(*e, u"capability_denied"_s);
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
            d->replaceProcess(*e, QStringLiteral("Extension restarted after update"));
            d->clearBinding(*e, QStringLiteral("connection_replaced"));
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
                && jsonqt::fieldValue(activeRelease, "review_digest") == jsonqt::fieldValue(activeRelease, "installed_digest")
                && !activeRelease.contains("probation")) {
                activeRelease.erase("review_digest");
                activeRelease.erase("auto_reason");
                d->releases.save(id, activeRelease);
            }
            const auto *migrated = Impl::currentConnection(*e);
            if (!deferStart && migrated && e->manifest.status.granted.contains(u"connections"_s) && migrated->fingerprint == e->manifest.fingerprint) {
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

Async::RequestId ExtensionHost::listAccounts(const QString &id,
                                             std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done)
{
    return d->request(id, QStringLiteral("accounts.list"), Json::object(),
        [this, id, done = std::move(done)](Async::Result<Json> reply) mutable {
            Async::Result<QVector<ExtensionAccountEntry>> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                QVector<ExtensionAccountEntry> accounts;
                QHash<QString, ExtensionArtworkDescriptor> listedAvatars;
                const auto topActiveAvatar = ExtensionArtworkDescriptor::parse(
                    jsonqt::fieldValue(*reply.value, "active_avatar"));
                if (topActiveAvatar) listedAvatars.insert(topActiveAvatar->ref, *topActiveAvatar);
                std::optional<ExtensionArtworkDescriptor> activeRowAvatar;
                QString activeLabel, activeHandle;
                bool hasActiveRow = false;
                for (const auto &obj : jsonqt::fieldArray(*reply.value, "accounts")) {
                    if (!obj.is_object()) continue;
                    ExtensionAccountEntry entry;
                    entry.id = jsonqt::qstr(obj, "id");
                    entry.label = plainText(jsonqt::qstr(obj, "label")).left(120);
                    entry.handle = plainText(jsonqt::qstr(obj, "handle")).left(120);
                    entry.active = jsonqt::boolField(obj, "active", false);
                    entry.isBrand = jsonqt::boolField(obj, "is_brand", false);
                    entry.avatar = ExtensionArtworkDescriptor::parse(jsonqt::fieldValue(obj, "avatar"));
                    if (!entry.label.isEmpty() || !entry.id.isEmpty()) {
                        if (entry.avatar) listedAvatars.insert(entry.avatar->ref, *entry.avatar);
                        if (entry.active) {
                            hasActiveRow = true;
                            activeLabel = entry.label;
                            activeHandle = entry.handle;
                            if (entry.avatar) activeRowAvatar = entry.avatar;
                        }
                        accounts.append(std::move(entry));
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

Async::RequestId ExtensionHost::switchAccount(const QString &id, const QString &accountId,
                                              const QString &label, const QString &handle,
                                              std::function<void(Async::Result<Json>)> done)
{
    if (accountId.toStdString() == ExtensionCatalogue::extensionOwnerAccountToken) {
        if (done) {
            d->post([done = std::move(done)]() mutable {
                done({0, 0, Async::Status::Failed, {},
                      {"invalid_connection", "Reserved account identifier"}});
            });
        }
        return 0;
    }
    Json params = {{"account_id", jsonqt::jstr(accountId)}};
    if (!label.isEmpty()) params["label"] = jsonqt::jstr(label);
    if (!handle.isEmpty()) params["handle"] = jsonqt::jstr(handle);
    return d->request(id, QStringLiteral("accounts.switch"), params,
        [this, id, label, handle, done = std::move(done)](Async::Result<Json> reply) mutable {
            if (reply.ok()) {
                if (auto *e = d->find(id)) {
                    const auto echoed = ExtensionConnectionRef::read(*reply.value);
                    if (!echoed || e->binding == echoed) {
                        const QString nextLabel = plainText(jsonqt::qstr(*reply.value, "account_label")).left(120);
                        const QString nextHandle = plainText(jsonqt::qstr(*reply.value, "account_handle")).left(120);
                        const auto nextAvatar = e->binding
                            ? ExtensionArtworkDescriptor::parse(jsonqt::fieldValue(*reply.value, "account_avatar"))
                            : std::nullopt;
                        e->accountLabel = nextLabel.isEmpty() ? label : nextLabel;
                        e->accountHandle = nextHandle.isEmpty() ? handle : nextHandle;
                        e->accountAvatar = nextAvatar;
                        d->retireUnauthorizedAccountAvatars(*e);
                        extensionsChanged();
                    }
                }
            }
            if (done) done(std::move(reply));
        });
}
bool ExtensionHost::beginSignIn(const QString &id, const ExtensionConnectionRef &connection, const QString &owner)
{
    auto *entry = d->find(id);
    if (!entry || !d->signInAvailable(*entry) || entry->binding != connection || owner.isEmpty()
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
ExtensionSignIn::View ExtensionHost::signInView(const QString &id, const QString &owner) const
{
    if (const auto *signIn = d->ownedSignIn(id, owner)) return signIn->view();
    return {};
}
void ExtensionHost::cancelSignIn(const QString &id, const QString &owner)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->end(ExtensionSignIn::State::Cancelled);
}
void ExtensionHost::answerSignIn(const QString &id, const QString &owner, const QString &ticket, const QString &value)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->answer(ticket, value);
}
std::shared_ptr<ExtensionSignIn::Launch> ExtensionHost::prepareSignInLaunch(const QString &id, const QString &owner,
                                                                        const QString &ticket)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) return signIn->prepareLaunch(ticket);
    return {};
}
void ExtensionHost::signInLaunched(const QString &id, const QString &owner, const QString &ticket, bool opened)
{
    if (auto *signIn = d->ownedSignIn(id, owner)) signIn->launched(ticket, opened);
}

MediaResolver &ExtensionHost::resolver() { return d->mediaResolver; }
bool ExtensionHost::isStorageHealthy() const
{
    return d->initialized && d->backlogsLoaded && d->storageHealthy && !d->outboxClosed;
}
bool ExtensionHost::canAdmitReportablePlayback(const QString &extensionId, QString *errorOut) const
{
    return d->canAdmitReportablePlayback(extensionId, errorOut);
}
void ExtensionHost::setQueueBridge(ExtensionQueueBridge bridge)
{
    d->queueBridge = std::move(bridge);
}
void ExtensionHost::correlateSessionListen(const QString &extensionId, const QString &sessionId,
                                           const QString &listenId, const QString &recordingId,
                                           const QString &occurrenceId, const QString &connectionId,
                                           std::function<void(bool, QString)> done)
{
    if (d->outboxClosing || extensionId.isEmpty() || sessionId.isEmpty() || listenId.isEmpty()) {
        if (done) done(false, QStringLiteral("storage_unavailable"));
        return;
    }
    ExtensionSessionListen row{extensionId, sessionId, listenId, recordingId, occurrenceId, connectionId, now()};
    d->outbox.correlateListen(std::move(row), [this, done = std::move(done)](bool ok, QString problem) mutable {
        if (!ok) {
            d->shutdownStorageClean = false;
            if (problem != QStringLiteral("listen_correlation_conflict")) d->storageFailure(problem);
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
    const qint64 budgetMs = std::max<qint64>(0, budget.count());
    d->shutdownDeadline = now() + budgetMs;
    d->correlationsDrained = !drainCorrelations;

    d->refreshPlaybackArtwork();
    d->waitingPlaybackCover = {};
    d->playbackCoverOfferFresh = false;
    d->playbackCoverRgba.clear();
    d->playbackCoverSha256.reset();
    d->playbackCoverFailureCode.clear();
    d->failPlaybackThumbWaiters(u"canceled"_s);
    if (const auto pending = std::exchange(d->playbackCoverRequest, 0)) d->abandonArtwork(pending, u"canceled"_s);
    d->abandonNavigationArtwork(this, u"canceled"_s);
    for (auto &[id, entry] : d->entries) d->clearLibraryCursors(entry);
    for (const auto &route : d->catalogueRoutes.keys()) d->failCatalogueRoute(route, 0, u"extension_unavailable"_s);
    d->readinessInvalidatedRoutes.clear();
    d->secrets.stop();
    d->releaseTimer.stop();
    d->autoDispatch.stop();
    d->releases.cancelDownload();
    if (d->activationCheck) d->activationCheck->cancel();
    const auto pendingLaunches = std::exchange(d->pendingLaunchCompletions, {});
    for (const auto &cb : pendingLaunches) {
        if (cb) cb(false, u"canceled"_s);
    }
    d->maintenance.stop();
    d->wakeTimer.stop();

    bool hasPermittedDrain = false;
    for (auto &[id, entry] : d->entries) {
        d->invalidateCatalogue(entry, u"canceled"_s);
        d->invalidateSignIn(entry);
        if (budgetMs > 0 && entry.enabled && entry.process && entry.process->ready()) {
            const auto activeLeases = entry.leases.values();
            if (!activeLeases.isEmpty() && entry.manifest.status.granted.contains(QStringLiteral("lease"))) {
                for (const auto &lease : activeLeases) d->sendLeaseRelease(entry, lease);
                entry.leases.clear();
                hasPermittedDrain = true;
            }
            if (entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                && (Impl::reportWork(entry) || entry.pendingWrites > 0
                    || entry.hasDrainableReportAppends()
                    || !entry.delivered.isEmpty() || entry.ackWriting)) {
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
                   return !kv.second.pendingReportAppends.isEmpty();
               })) {
        d->shutdownStorageClean = false;
    }

    if (hasPermittedDrain) {
        d->shutdownDraining = true;
        d->shutdownDrainUntil = now() + std::min<qint64>(budgetMs / 2, 500);
        for (auto &[id, entry] : d->entries) {
            if (entry.enabled && entry.process && entry.process->ready()
                && entry.manifest.status.granted.contains(QStringLiteral("playback.report"))
                && (Impl::reportWork(entry) || !entry.delivered.isEmpty())) {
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
ExtensionProcess *ExtensionHost::processForTest(const QString &id) const
{
    if (!d) return nullptr;
    if (id.isEmpty()) {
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
    const auto id = jsonqt::qstr(args, "id");
    const auto target = jsonqt::qstr(args, "target");
    const auto verb = jsonqt::qstr(args, "action");
    const auto invalid = u"Reports changed or are unavailable. Review the reports again."_s;
    auto *entry = d->find(id);
    if (!entry || target.isEmpty() || !isStorageHealthy() || d->shuttingDown || entry->managingReports
        || entry->opening || entry->removing || entry->updating || entry->totalPendingWrites())
        return done(failure(invalid));
    const auto match = std::ranges::find_if(entry->reports, [&](const auto &group) {
        return target == Impl::reportTarget(*entry, group);
    });
    if (match == entry->reports.end()) return done(failure(invalid));
    ExtensionReportAction action;
    if (verb == u"discard" && args.is_object() && args.size() == 4 && jsonqt::boolField(args, "confirmed", false)) {
        action = ExtensionReportAction::Discard;
    } else if (verb == u"hide" && args.is_object() && args.size() == 3 && match->visible) {
        action = ExtensionReportAction::Hide;
    } else if (verb == u"retry" && args.is_object() && args.size() == 3 && Impl::canRetryReport(*entry, *match)
               && d->eligible(*entry)) {
        action = ExtensionReportAction::ValidateRetry;
    } else {
        return done(failure(u"Select an available report action and confirm any discard."_s));
    }
    const auto *row = Impl::currentConnection(*entry);
    const auto ref = row ? row->status.ref : ExtensionConnectionRef{};
    entry->managingReports = true;
    d->outbox.manageReports(*match, ref, entry->connections.size(), action,
        [this, done = std::move(done), id, target, action, group = *match, invalid](bool ok, QString problem) {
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

Json ExtensionHost::handleIpc(const QString &command, const Json &args)
{
    if (command == QStringLiteral("extensions-log")) {
        const QString id = jsonqt::qstr(args, "id");
        const auto *entry = d->find(id);
        if (!entry) return failure(QStringLiteral("Unknown extension"));
        return muzaiten::SecretRedactor::global().redactJson(Json{
            {"ok", true},
            {"id", jsonqt::jstr(id)},
            {"lines", jsonqt::toJsonStringArray(entry->diagnostics->entries())},
        });
    }
    if (command == QStringLiteral("extensions-list") || command == QStringLiteral("extensions-status")) {
        Json values = Json::array();
        const QString id = jsonqt::qstr(args, "id");
        for (const auto &status : extensionStatuses(id, command == u"extensions-status"_s)) {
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
            {"storage_error", jsonqt::jstr(d->storageError)},
        });
    }
    const QString id = jsonqt::qstr(args, "id");
    if (command == QStringLiteral("extensions-enable") || command == QStringLiteral("extensions-disable")) {
        const bool enable = command == QStringLiteral("extensions-enable");
        QStringList grants;
        if (const Json *value = jsonqt::findField(args, "grants")) {
            if (!enable || !value->is_array() || value->size() > 64)
                return failure(QStringLiteral("Extension grants must be a list of optional capabilities"));
            for (const auto &grant : *value) {
                const QString g = jsonqt::qstrVal(grant);
                if (!grant.is_string() || g.isEmpty())
                    return failure(QStringLiteral("Invalid optional extension capability"));
                grants.append(g);
            }
        }
        if (!setEnabled(id, enable, jsonqt::boolField(args, "acknowledge_backlog", false), grants))
            return failure(lastError());
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == QStringLiteral("extensions-connect")) {
        auto *entry = d->find(id);
        if (!entry || !d->backlogsLoaded || entry->removing || !entry->manifest.status.granted.contains(QStringLiteral("connections")))
            return failure(QStringLiteral("Extension connections are unavailable or need approval"));
        if (!d->eligible(*entry)) return failure(QStringLiteral("Extension is unavailable or needs approval"));
        if (entry->process && entry->process->ready()
            && (entry->reopenRejected || (!entry->binding && !Impl::currentConnection(*entry)))) {
            // A helper that was refused after removal gets a new handshake.
            d->replaceProcess(*entry, QStringLiteral("Extension restarted for connection"));
            entry->opening.reset();
        }
        entry->allowAfterRemoval = true;
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        if (!d->start(*entry)) { entry->allowAfterRemoval = false; return failure(QStringLiteral("Extension could not start")); }
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == QStringLiteral("extensions-remove-connection")) {
        auto *entry = d->find(id);
        const auto ref = ExtensionConnectionRef::read(args);
        if (!entry || !ref || !d->removeConnection(*entry, *ref))
            return failure(QStringLiteral("Extension connection is stale or unavailable"));
        return Json{{"ok", true}, {"accepted", true}};
    }
    if (command == QStringLiteral("extensions-invoke")) {
        const auto *entry = d->find(id);
        const QString action = jsonqt::qstr(args, "action");
        if (!entry || !entry->enabled || entry->blocked || !entry->manifest.status.granted.contains(QStringLiteral("actions"))) return failure(QStringLiteral("Extension is disabled or unavailable"));
        if (std::none_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(), [&](const auto &a) { return a.id == action; }))
            return failure(QStringLiteral("Unknown extension action"));
        if (const Json *inputVal = jsonqt::findField(args, "input"); inputVal && !inputVal->is_object())
            return failure(QStringLiteral("Extension input must be an object"));
        const auto request = invokeAction(id, action, jsonqt::fieldObject(args, "input"), [this](auto result) {
            if (result.ok()) actionReady(std::move(*result.value));
            else notice(QString::fromStdString(result.error.message), 10000);
        });
        return Json{{"ok", true}, {"accepted", true}, {"request", static_cast<qint64>(request)}};
    }
    return failure(QStringLiteral("Unknown extension command"));
}
