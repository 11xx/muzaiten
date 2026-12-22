#include "runtime/RuntimeIpcV2Internal.h"

namespace {

using muzaiten::runtime_ipc_detail::hashHexShort;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::parseClampedInt;

constexpr qsizetype kMaxArtworkNegativeCacheEntries = 4096;

constexpr qsizetype kArtworkSyncMaxItems = 96;
constexpr qsizetype kArtworkReadyMaxBatch = 64;
constexpr int kLocalArtworkLimit = 16;
constexpr int kArtworkReadyCoalesceMs = 16;
constexpr qint64 kArtworkDwellLocalMs = 100;
constexpr qint64 kArtworkDwellExtensionMs = 150;
constexpr qint64 kArtworkDwellIdleOverrideMs = 80;
constexpr qint64 kArtworkPrefetchIdleMs = 250;

qint64 artworkSyncNowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool isValidSha256HexString(const QString &s) noexcept
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!ok) return false;
    }
    return true;
}

QString bytesToLowerHexString(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty()) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    QString out;
    out.reserve(static_cast<qsizetype>(bytes.size() * 2));
    for (const std::uint8_t b : bytes) {
        out.append(QLatin1Char(kHex[b >> 4]));
        out.append(QLatin1Char(kHex[b & 0x0FU]));
    }
    return out;
}

QJsonObject buildArtworkSyncResultObject(const QString &key,
                                         const QString &status,
                                         const QString &path,
                                         const QString &contentId,
                                         int tier,
                                         bool opaque,
                                         std::optional<std::uint32_t> avgRgb,
                                         const QString &paletteHex = {},
                                         const QString &placeholderHex = {})
{
    QJsonObject obj{
        {QStringLiteral("key"), key},
        {QStringLiteral("status"), status},
        {QStringLiteral("path"), path},
        {QStringLiteral("content_id"), contentId},
        {QStringLiteral("tier"), tier},
        {QStringLiteral("opaque"), opaque},
    };
    if (avgRgb.has_value()) obj.insert(QStringLiteral("avg_rgb"), static_cast<qint64>(*avgRgb));
    if (!paletteHex.isEmpty()) obj.insert(QStringLiteral("palette"), paletteHex);
    if (!placeholderHex.isEmpty()) obj.insert(QStringLiteral("placeholder"), placeholderHex);
    return obj;
}

muzaiten::artwork::Priority parseArtworkPriority(const QJsonObject &args, bool isCurrentTrack) noexcept
{
    const QString p = args.value(QStringLiteral("priority")).toString().trimmed().toLower();
    if (p == QLatin1String("critical") || p == QLatin1String("p0")) return muzaiten::artwork::Priority::Critical;
    if (p == QLatin1String("prefetch") || p == QLatin1String("p2")) return muzaiten::artwork::Priority::Prefetch;
    if (p == QLatin1String("viewport") || p == QLatin1String("p1")) return muzaiten::artwork::Priority::Viewport;
    return isCurrentTrack ? muzaiten::artwork::Priority::Critical : muzaiten::artwork::Priority::Viewport;
}

QString localArtworkNegativeKey(const QString &directory, const QString &filePath, int tier)
{
    return directory + QLatin1Char('\x1f') + filePath + QLatin1Char('\x1f') + QString::number(tier);
}

muzaiten::artwork::ExtensionRequest coverRequest(
    const QString &extension, const QString &owner, const QString &subject,
    const QString &ref, const QString &sha, bool provisional)
{
    return {extension.toStdString(), owner.toStdString(), subject.toStdString(),
            ref.toStdString(), sha.toStdString(), provisional};
}

QString extensionArtworkNegativeKey(const QString &extensionId, const QString &connectionId,
                                    const QString &artworkRef, const QString &sha256, int tier)
{
    return extensionId + QLatin1Char('\x1f') + connectionId + QLatin1Char('\x1f')
        + artworkRef + QLatin1Char('\x1f') + sha256 + QLatin1Char('\x1f')
        + QString::number(tier);
}

} // namespace

bool RuntimeIpcV2::localArtworkMissCurrent(const QString &key, const QString &directory, const QString &file) const
{
    return m_localArtworkMisses.contains(key) && m_artworkStore
        && m_artworkStore->localMissCurrent(QFile::encodeName(directory).toStdString(),
                                           QFile::encodeName(file).toStdString());
}

void RuntimeIpcV2::rememberLocalArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_localArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_localArtworkMisses.clear();
    }
    m_localArtworkMisses.insert(key);
}

void RuntimeIpcV2::rememberExtensionArtworkMiss(const QString &key)
{
    if (key.isEmpty()) return;
    if (m_extensionArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_extensionArtworkMisses.clear();
    }
    m_extensionArtworkMisses.insert(key);
}

void RuntimeIpcV2::publishArtworkUpdatedEvent(const QString &cacheKey, const QString &path, bool invalidated,
                                              const QString &contentId, int tier)
{
    QJsonObject extra{
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("path"), path},
        {QStringLiteral("invalidated"), invalidated},
    };
    if (!contentId.isEmpty()) extra.insert(QStringLiteral("content_id"), contentId);
    if (tier > 0) extra.insert(QStringLiteral("tier"), tier);
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("artwork_updated")}, extra);
}

QJsonObject RuntimeIpcV2::buildArtworkMissReply(const QString &missStatus,
                                                bool isCurrentTrack, const QString &currentTrackIdentity)
{
    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack && missStatus == QLatin1String("definitive_missing")) {
        m_currentArtworkPath.clear();
    }
    return {
        {QStringLiteral("hit"), false},
        {QStringLiteral("status"), missStatus},
        {QStringLiteral("key"), QString{}},
        {QStringLiteral("cache_key"), QString{}},
        {QStringLiteral("content_id"), QString{}},
        {QStringLiteral("tier"), 0},
        {QStringLiteral("width"), 0},
        {QStringLiteral("height"), 0},
        {QStringLiteral("mime"), QStringLiteral("image/jpeg")},
        {QStringLiteral("opaque"), true},
    };
}

QJsonObject RuntimeIpcV2::buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                                 const QString &delivery,
                                                 bool isCurrentTrack, const QString &currentTrackIdentity,
                                                 QString *cacheKeyOut, QString *pathOut)
{
    if (cacheKeyOut != nullptr) cacheKeyOut->clear();
    if (pathOut != nullptr) pathOut->clear();

    if (res.status != muzaiten::artwork::ResolveStatus::Ready || res.contentId.empty() || res.path.empty()) {
        const QString missStatus = (res.status == muzaiten::artwork::ResolveStatus::TransientMissing
                                    || res.status == muzaiten::artwork::ResolveStatus::Superseded)
            ? QStringLiteral("transient_missing")
            : QStringLiteral("definitive_missing");
        return buildArtworkMissReply(missStatus, isCurrentTrack, currentTrackIdentity);
    }

    const QString contentId = QString::fromStdString(res.contentId);
    const QString cacheKey = contentId + QLatin1Char('-') + QString::number(res.tier);
    const QString path = QFile::decodeName(QByteArray::fromStdString(res.path));
    const QString mime = (res.format == muzaiten::artwork::RenditionFormat::Png)
        ? QStringLiteral("image/png")
        : QStringLiteral("image/jpeg");

    if (cacheKeyOut != nullptr) *cacheKeyOut = cacheKey;
    if (pathOut != nullptr) *pathOut = path;

    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack) {
        m_currentArtworkTrackIdentity = currentTrackIdentity;
        m_currentArtworkKey = cacheKey;
        m_currentArtworkPath = path;
    }

    QJsonObject out{
        {QStringLiteral("hit"), true},
        {QStringLiteral("status"), QStringLiteral("ready")},
        {QStringLiteral("key"), cacheKey},
        {QStringLiteral("cache_key"), cacheKey},
        {QStringLiteral("content_id"), contentId},
        {QStringLiteral("tier"), res.tier},
        {QStringLiteral("width"), res.width},
        {QStringLiteral("height"), res.height},
        {QStringLiteral("mime"), mime},
        {QStringLiteral("opaque"), res.opaque},
        {QStringLiteral("avg_rgb"), static_cast<qint64>(res.avgRgb)},
    };
    if (delivery == QLatin1String("base64")) {
        const QByteArray raw(reinterpret_cast<const char *>(res.bytes.data()),
                             static_cast<qsizetype>(res.bytes.size()));
        if (raw.isEmpty()) {
            return makeError(QStringLiteral("Failed to read cached artwork bytes"));
        }
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(raw.toBase64()));
    } else if (!path.isEmpty()) {
        out.insert(QStringLiteral("path"), path);
    } else if (delivery == QLatin1String("auto") && !res.bytes.empty()) {
        const QByteArray raw(reinterpret_cast<const char *>(res.bytes.data()),
                             static_cast<qsizetype>(res.bytes.size()));
        out.insert(QStringLiteral("bytes_b64"), QString::fromLatin1(raw.toBase64()));
    } else {
        return makeError(QStringLiteral("Failed to resolve artwork path"));
    }
    return out;
}

QJsonObject RuntimeIpcV2::buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const
{
    return {
        {QStringLiteral("persistent"), st.persistent},
        {QStringLiteral("budget_mode"), st.isFixedBudget ? QStringLiteral("fixed") : QStringLiteral("auto")},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("used_bytes"), static_cast<qint64>(st.usedBytes)},
        {QStringLiteral("entry_count"), static_cast<qint64>(st.entryCount)},
        {QStringLiteral("auto_ceiling_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        // Backwards-compatible aliases for existing IPC clients & tests.
        {QStringLiteral("covers"), static_cast<qint64>(st.entryCount)},
        {QStringLiteral("payload_bytes"), static_cast<qint64>(st.usedBytes)},
        {QStringLiteral("disk_bytes"), static_cast<qint64>(st.diskBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("user_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("recommended_budget_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("limited_by_free_space"), st.limitedByFreeSpace},
    };
}

QJsonObject RuntimeIpcV2::handleArtworkResolve(const QJsonObject &args)
{
    QString source = args.value(QStringLiteral("source")).toString().trimmed().toLower();
    const QString reqKey = args.value(QStringLiteral("key")).toString().trimmed();
    QString directory = args.value(QStringLiteral("directory")).toString();
    QString path = args.value(QStringLiteral("path")).toString();
    QString extensionId = args.value(QStringLiteral("extension_id")).toString();
    QString connectionId = args.value(QStringLiteral("connection_id")).toString();
    QString artworkRef = args.value(QStringLiteral("artwork_ref")).toString();
    QString sha256 = args.value(QStringLiteral("sha256")).toString();
    QString mediaUri = args.value(QStringLiteral("media_uri")).toString().trimmed();
    if (mediaUri.isEmpty()) {
        if (reqKey.startsWith(QLatin1String("muzaiten-ext:"))) mediaUri = reqKey;
        else if (path.startsWith(QLatin1String("muzaiten-ext:"))) mediaUri = path;
    }
    QString recordingId = args.value(QStringLiteral("recording_id")).toString().trimmed();
    QString releaseId = args.value(QStringLiteral("release_id")).toString().trimmed();
    QString listingId = args.value(QStringLiteral("listing_id")).toString().trimmed();
    const bool preferRelease = args.value(QStringLiteral("prefer_release")).toBool(true);
    const bool forceCheck = args.value(QStringLiteral("force_check")).toBool(false);
    const int requestedSize = parseClampedInt(args, QStringLiteral("size"), 256, 16, ArtworkSizing::kMaxCoverSize);
    QString delivery = args.value(QStringLiteral("delivery")).toString().trimmed().toLower();
    if (delivery.isEmpty()) delivery = QStringLiteral("path");
    if (delivery != QLatin1String("path") && delivery != QLatin1String("base64") && delivery != QLatin1String("auto")) {
        return makeError(QStringLiteral("artwork-resolve \"delivery\" must be path, base64, or auto"),
                         QStringLiteral("invalid-request"));
    }

    const bool isCoreKey = reqKey.startsWith(QLatin1String("core:"));
    if (isCoreKey) {
        const QString coreId = reqKey.mid(5).trimmed();
        if (recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) recordingId = coreId;
        if (releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) releaseId = coreId;
    }

    bool isCurrentTrack = false;
    QString currentIdentity;
    QString subjectUri;
    QString mediaItem;
    QString subjectConnectionId;
    bool subjectConnectionKnown = false;
    bool subjectProvisional = args.value(QStringLiteral("provisional")).toBool()
        || args.value(QStringLiteral("ext_artwork_provisional")).toBool();
    bool metaCacheBlockedByPin = false;
    if (source == QLatin1String("current")) {
        isCurrentTrack = true;
        const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
        if (cur.path.isEmpty()) {
            return buildArtworkMissReply(QStringLiteral("definitive_missing"), false, {});
        }
        currentIdentity = artworkKeyForTrack(cur);
        if (cur.localCatalogue) {
            if (recordingId.isEmpty()) {
                recordingId = !cur.localCatalogue->canonicalRecording.isEmpty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
            }
            if (releaseId.isEmpty()) releaseId = cur.localCatalogue->release;
        }
        listingId = cur.extensionListingId;
        if (cur.hasServiceSource()) {
            source = QStringLiteral("extension");
            if (mediaUri.isEmpty()) mediaUri = cur.path;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extensionId = media->extensionId;
                subjectUri = media->toUri();
                mediaItem = media->item;
            } else if (cur.extensionListing) {
                extensionId = cur.extensionListing->ownerExtension;
            }
            connectionId = cur.extensionConnectionId;
            artworkRef = cur.extensionArtworkRef;
            sha256 = cur.extensionArtworkSha256;
            subjectProvisional = cur.extensionArtworkProvisional;
            subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                ? QString{}
                : cur.extensionConnectionId;
            subjectConnectionKnown = true;
        } else {
            source = QStringLiteral("local");
            path = cur.path;
            directory = !cur.parentDir.isEmpty() ? cur.parentDir : QFileInfo(cur.path).absolutePath();
        }
    } else if (source.isEmpty()) {
        if (isCoreKey) {
            source = QStringLiteral("core");
        } else {
            source = (!extensionId.isEmpty() || !artworkRef.isEmpty() || isExtensionMedia(mediaUri))
                ? QStringLiteral("extension")
                : QStringLiteral("local");
        }
    }

    const bool allowNowPlaying1024 = isCurrentTrack || args.value(QStringLiteral("now_playing")).toBool(false);
    const int tier = ArtworkSizing::canonicalTier(requestedSize, allowNowPlaying1024);
    const muzaiten::artwork::Priority priority = parseArtworkPriority(args, isCurrentTrack);
    const bool readBytes = (delivery == QLatin1String("base64"));

    if (artworkRef.isEmpty() && !mediaUri.isEmpty()
        && (source == QLatin1String("extension")
            || (source == QLatin1String("local") && mediaUri.startsWith(QLatin1String("muzaiten-ext:"))))) {
        if (const auto hint = m_core.lookupCachedExtensionArtwork(mediaUri, connectionId, &metaCacheBlockedByPin)) {
            source = QStringLiteral("extension");
            if (extensionId.isEmpty()) extensionId = hint->extensionId;
            artworkRef = hint->artworkRef;
            subjectProvisional = hint->provisional;
            subjectConnectionId = hint->isPublic
                ? QString{}
                : (!hint->connectionId.isEmpty() ? hint->connectionId : connectionId);
            subjectConnectionKnown = true;
            if (sha256.isEmpty() && !hint->artworkSha256.isEmpty()) sha256 = hint->artworkSha256;
            if (listingId.isEmpty() && !hint->listingId.isEmpty()) listingId = hint->listingId;
            if (recordingId.isEmpty() && !hint->recordingId.isEmpty()) recordingId = hint->recordingId;
            if (releaseId.isEmpty() && !hint->releaseId.isEmpty()) releaseId = hint->releaseId;
        }
    }
    if (source == QLatin1String("local") && directory.isEmpty() && path.isEmpty() && !mediaUri.isEmpty()) {
        if (const auto parsed = MediaRef::fromUri(mediaUri)) {
            source = QStringLiteral("extension");
            if (extensionId.isEmpty()) extensionId = parsed->extensionId;
            if (subjectUri.isEmpty()) subjectUri = parsed->toUri();
            if (mediaItem.isEmpty()) mediaItem = parsed->item;
        }
    }

    auto attachCoreHints = [](QJsonObject obj, const QString &pal, const QString &ph,
                              const QString &contentId = {}) -> QJsonObject {
        if (!pal.isEmpty()) obj.insert(QStringLiteral("palette"), pal);
        if (!ph.isEmpty()) obj.insert(QStringLiteral("placeholder"), ph);
        if (!contentId.isEmpty() && obj.value(QStringLiteral("content_id")).toString().isEmpty()) {
            obj.insert(QStringLiteral("content_id"), contentId);
        }
        return obj;
    };

    auto makeReadyFromProbe = [&](const muzaiten::artwork::ProbeResult &probe,
                                  const QString &pal, const QString &ph) -> QJsonObject {
        muzaiten::artwork::ResolveResult r;
        r.status = muzaiten::artwork::ResolveStatus::Ready;
        r.contentId = probe.contentId;
        r.tier = probe.tier;
        r.width = probe.tier;
        r.height = probe.tier;
        r.format = probe.format;
        r.opaque = probe.opaque;
        r.avgRgb = probe.avgRgb;
        r.path = probe.path;
        if (readBytes && !probe.path.empty()) {
            QFile f(QFile::decodeName(QByteArray::fromStdString(probe.path)));
            if (f.open(QIODevice::ReadOnly)) {
                const QByteArray raw = f.readAll();
                r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw.constData()),
                               reinterpret_cast<const std::uint8_t *>(raw.constData()) + raw.size());
            }
        }
        return attachCoreHints(buildArtworkStoreReply(r, delivery, isCurrentTrack, currentIdentity), pal, ph);
    };

    QString corePaletteHex;
    QString corePlaceholderHex;
    QString coreContentId;
    bool isCoreFallbackLocal = false;

    if (source == QLatin1String("core")
        || (source == QLatin1String("local") && directory.isEmpty() && path.isEmpty()
            && (!recordingId.isEmpty() || !releaseId.isEmpty()))) {
        if (recordingId.isEmpty() && releaseId.isEmpty()) {
            return buildArtworkMissReply(QStringLiteral("missing"), isCurrentTrack, currentIdentity);
        }
        const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
            nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
            /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
        corePaletteHex = coreLookup.paletteHex;
        corePlaceholderHex = coreLookup.placeholderHex;
        coreContentId = coreLookup.contentId;
        if (coreLookup.warmHit.hit) {
            const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
            ensureArtworkStore()->touchRenditions(
                std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
            return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
        }
        if (!coreLookup.fallbackLocalPath.isEmpty()) {
            source = QStringLiteral("local");
            path = coreLookup.fallbackLocalPath;
            directory = QFileInfo(path).absolutePath();
            isCoreFallbackLocal = true;
        } else {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
    }

    if (source == QLatin1String("local")) {
        if (directory.isEmpty() && !path.isEmpty()) {
            directory = QFileInfo(path).absolutePath();
        }
        if (directory.isEmpty() && path.isEmpty()) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), false, {}),
                corePaletteHex, corePlaceholderHex);
        }
        QString negKey = localArtworkNegativeKey(directory, path, tier);
        if (!forceCheck) {
            // 1. Direct alias warm hit always wins over Core.
            const auto directProbe = ensureArtworkStore()->probeLocal(
                QFile::encodeName(directory).toStdString(),
                QFile::encodeName(path).toStdString(),
                tier, allowNowPlaying1024);
            if (directProbe.hit) {
                if (!isCoreFallbackLocal) reconcileLocalArtwork(directory, path, directProbe.contentId, tier);
                m_localArtworkMisses.remove(negKey);
                const std::pair<std::string, int> touchPair{directProbe.contentId, directProbe.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                return makeReadyFromProbe(directProbe, corePaletteHex, corePlaceholderHex);
            }
            if (localArtworkMissCurrent(negKey, directory, path)) {
                // Local file was already confirmed missing: fall back to Core now.
                bool switchedToFallbackLocal = false;
                if (!isCoreFallbackLocal && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                    const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                        nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                        /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                    if (!coreLookup.paletteHex.isEmpty()) corePaletteHex = coreLookup.paletteHex;
                    if (!coreLookup.placeholderHex.isEmpty()) corePlaceholderHex = coreLookup.placeholderHex;
                    if (!coreLookup.contentId.isEmpty()) coreContentId = coreLookup.contentId;
                    if (coreLookup.warmHit.hit) {
                        const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                        ensureArtworkStore()->touchRenditions(
                            std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                        return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
                    }
                    if (!coreLookup.fallbackLocalPath.isEmpty() && coreLookup.fallbackLocalPath != path) {
                        const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                        const QString fbNegKey = localArtworkNegativeKey(fbDir, coreLookup.fallbackLocalPath, tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            path = coreLookup.fallbackLocalPath;
                            directory = fbDir;
                            negKey = fbNegKey;
                            isCoreFallbackLocal = true;
                            switchedToFallbackLocal = true;
                        }
                    }
                }
                if (!switchedToFallbackLocal) {
                    return attachCoreHints(
                        buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                        corePaletteHex, corePlaceholderHex, coreContentId);
                }
            } else if (!isCoreFallbackLocal && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                // Cold local file: decode its own art first; only fetch Core hints for metadata.
                const CoreArtworkLookup hints = resolveArtworkViaCore(
                    nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, /*hintsOnly=*/true);
                if (!hints.paletteHex.isEmpty()) corePaletteHex = hints.paletteHex;
                if (!hints.placeholderHex.isEmpty()) corePlaceholderHex = hints.placeholderHex;
            }
        } else {
            m_localArtworkMisses.remove(negKey);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }

        const QPointer<RuntimeIpcV2> guard(this);
        const quint64 generation = m_artworkGeneration;
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::string dirStd = QFile::encodeName(directory).toStdString();
        const std::string pathStd = QFile::encodeName(path).toStdString();
        const std::string legacyDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, pathStd, tier);
        trackLegacyArtworkDedupKey(legacyDedupKey);
        ensureArtworkStore()->resolveLocalAsync(
            dirStd, pathStd,
            tier, allowNowPlaying1024, priority, forceCheck, readBytes,
            [guard, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
             path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
             forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!guard) return;
                QMetaObject::invokeMethod(
                    guard.data(),
                    [guard, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
                     path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
                     forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        if (!guard) return;
                        guard->releaseLegacyArtworkDedupKey(legacyDedupKey);
                        if (guard->m_shuttingDown || !*sharedReply) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            guard->m_localArtworkMisses.remove(negKey);
                            QString cacheKey;
                            QString materializedPath;
                            QJsonObject payload = guard->buildArtworkStoreReply(
                                res, delivery, isCurrentTrack, currentIdentity, &cacheKey, &materializedPath);
                            if (!corePaletteHex.isEmpty()) payload.insert(QStringLiteral("palette"), corePaletteHex);
                            if (!corePlaceholderHex.isEmpty()) payload.insert(QStringLiteral("placeholder"), corePlaceholderHex);
                            (*sharedReply)(payload);
                            if (!payload.contains(QStringLiteral("error")) && res.newlyMaterialized) {
                                guard->publishArtworkUpdatedEvent(
                                    cacheKey, materializedPath, /*invalidated=*/false,
                                    QString::fromStdString(res.contentId), res.tier);
                            }
                            if (generation == guard->m_artworkGeneration && !isCoreFallbackLocal)
                                guard->reconcileLocalArtwork({}, path, res.contentId, tier, &res);
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == guard->m_artworkGeneration) {
                            guard->rememberLocalArtworkMiss(negKey);
                        }
                        QString pal = corePaletteHex;
                        QString ph = corePlaceholderHex;
                        QString fallbackContentId;
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                            const CoreArtworkLookup coreLookup = guard->resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.isEmpty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.isEmpty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.isEmpty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                guard->ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                muzaiten::artwork::ResolveResult r;
                                r.status = muzaiten::artwork::ResolveStatus::Ready;
                                r.contentId = coreLookup.warmHit.contentId;
                                r.tier = coreLookup.warmHit.tier;
                                r.width = coreLookup.warmHit.tier;
                                r.height = coreLookup.warmHit.tier;
                                r.format = coreLookup.warmHit.format;
                                r.opaque = coreLookup.warmHit.opaque;
                                r.avgRgb = coreLookup.warmHit.avgRgb;
                                r.path = coreLookup.warmHit.path;
                                if (readBytes && !r.path.empty()) {
                                    QFile f(QFile::decodeName(QByteArray::fromStdString(r.path)));
                                    if (f.open(QIODevice::ReadOnly)) {
                                        const QByteArray raw = f.readAll();
                                        r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw.constData()),
                                                       reinterpret_cast<const std::uint8_t *>(raw.constData()) + raw.size());
                                    }
                                }
                                QJsonObject payload = guard->buildArtworkStoreReply(
                                    r, delivery, isCurrentTrack, currentIdentity);
                                if (!pal.isEmpty()) payload.insert(QStringLiteral("palette"), pal);
                                if (!ph.isEmpty()) payload.insert(QStringLiteral("placeholder"), ph);
                                (*sharedReply)(payload);
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.isEmpty() && coreLookup.fallbackLocalPath != path) {
                                const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                                const QString fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!guard->localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    const std::string fbDirStd = QFile::encodeName(fbDir).toStdString();
                                    const std::string fbPathStd = QFile::encodeName(coreLookup.fallbackLocalPath).toStdString();
                                    const std::string fbDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        fbDirStd, fbPathStd, tier);
                                    guard->trackLegacyArtworkDedupKey(fbDedupKey);
                                    guard->ensureArtworkStore()->resolveLocalAsync(
                                        fbDirStd, fbPathStd,
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, readBytes,
                                        [guard, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                         generation, fbDedupKey, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!guard) return;
                                            QMetaObject::invokeMethod(
                                                guard.data(),
                                                [guard, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                                 generation, fbDedupKey, pal, ph,
                                                 fbRes = std::move(fbRes)]() mutable {
                                                    if (!guard) return;
                                                    guard->releaseLegacyArtworkDedupKey(fbDedupKey);
                                                    if (guard->m_shuttingDown || !*sharedReply) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        guard->m_localArtworkMisses.remove(fbNegKey);
                                                        QJsonObject payload = guard->buildArtworkStoreReply(
                                                            fbRes, delivery, isCurrentTrack, currentIdentity);
                                                        if (!pal.isEmpty()) payload.insert(QStringLiteral("palette"), pal);
                                                        if (!ph.isEmpty()) payload.insert(QStringLiteral("placeholder"), ph);
                                                        (*sharedReply)(payload);
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == guard->m_artworkGeneration) {
                                                        guard->rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    QJsonObject missPayload = guard->buildArtworkMissReply(
                                                        QStringLiteral("definitive_missing"),
                                                        isCurrentTrack && generation == guard->m_artworkGeneration,
                                                        currentIdentity);
                                                    if (!pal.isEmpty()) missPayload.insert(QStringLiteral("palette"), pal);
                                                    if (!ph.isEmpty()) missPayload.insert(QStringLiteral("placeholder"), ph);
                                                    (*sharedReply)(missPayload);
                                                },
                                                Qt::QueuedConnection);
                                        });
                                    return;
                                }
                            }
                        }
                        const QString missStatus = definitive
                            ? QStringLiteral("definitive_missing")
                            : QStringLiteral("transient_missing");
                        QJsonObject missPayload = guard->buildArtworkMissReply(
                            missStatus, isCurrentTrack && generation == guard->m_artworkGeneration, currentIdentity);
                        if (!pal.isEmpty()) missPayload.insert(QStringLiteral("palette"), pal);
                        if (!ph.isEmpty()) missPayload.insert(QStringLiteral("placeholder"), ph);
                        if (!fallbackContentId.isEmpty()) missPayload.insert(QStringLiteral("content_id"), fallbackContentId);
                        (*sharedReply)(missPayload);
                    },
                    Qt::QueuedConnection);
            });
        return {};
    }

    if (source == QLatin1String("extension")) {
        const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            args.value(QStringLiteral("route_id")).toString());
        const QString artworkHandle = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            args.value(QStringLiteral("artwork_handle")).toString());
        const bool hasExplicitDetail = args.contains(QStringLiteral("detail"));
        const bool explicitDetail = args.value(QStringLiteral("detail")).toBool(false);
        const quint64 explicitSerial = args.contains(QStringLiteral("serial"))
            ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("serial")).toInteger(0)))
            : 0;

        QString matchedRouteId;
        QString matchedHandle;
        quint64 matchedSerial = 0;
        bool matchedDetail = false;

        if (args.contains(QStringLiteral("artwork_handle"))) {
            const auto route = m_catalogueRoutes.constFind(routeId);
            const auto stale = [&] {
                return buildArtworkMissReply(QStringLiteral("transient_missing"), isCurrentTrack, currentIdentity);
            };
            if (route == m_catalogueRoutes.cend() || !m_core.m_ipc || !route->lastSession
                || route->clientId != m_core.m_ipc->currentIpcClientId()) return stale();
            const auto *found = hasExplicitDetail && !explicitDetail ? nullptr : route->artwork(artworkHandle, true);
            matchedDetail = found != nullptr;
            if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->artwork(artworkHandle, false);
            matchedSerial = matchedDetail ? route->lastDetailSerial : route->lastPageSerial;
            if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) return stale();
            matchedRouteId = routeId;
            matchedHandle = artworkHandle;
            extensionId = route->extensionId;
            connectionId = route->lastSession->connection.id;
            artworkRef = found->ref;
            sha256 = found->sha256 ? QString::fromLatin1(found->sha256->toHex()) : QString{};
            const auto meta = route->artworkMeta(artworkHandle, matchedDetail);
            subjectUri = meta.subjectUri;
            mediaItem = meta.mediaItem;
            subjectConnectionId = meta.subjectConnectionId;
            subjectConnectionKnown = true;
            subjectProvisional = meta.subjectProvisional;
        } else if (!mediaUri.isEmpty()) {
            if (const auto parsed = MediaRef::fromUri(mediaUri)) {
                if (extensionId.isEmpty()) extensionId = parsed->extensionId;
                if (subjectUri.isEmpty()) subjectUri = parsed->toUri();
                if (mediaItem.isEmpty()) mediaItem = parsed->item;
            }
        }
        if (!subjectConnectionKnown) {
            subjectConnectionId = connectionId;
        }

        if (m_artworkVersions.size() >= 256) {
            m_artworkVersions.removeIf([](auto it) { return it.value().expired(); });
        }
        const auto version = artworkVersion(extensionId, subjectConnectionId, subjectUri,
                                            artworkRef, sha256, subjectProvisional, forceCheck);
        const bool isAccountAvatar = args.value(QStringLiteral("account_avatar")).toBool(false);
        const bool hasLiveCatalogueHandle = !isAccountAvatar && !matchedRouteId.isEmpty()
            && !matchedHandle.isEmpty() && matchedSerial > 0;
        // An account-scoped metadata entry blocks reading the private cached
        // artworkRef, not a public mediaItem fetch when connectionId is empty.
        const bool allowMediaItemFetch = !isAccountAvatar && !mediaItem.isEmpty()
            && (!metaCacheBlockedByPin || connectionId.isEmpty());
        const bool canFetchByRefOrItem = isAccountAvatar
            ? (m_core.m_extensions != nullptr
               && !extensionId.isEmpty() && !artworkRef.isEmpty()
               && m_core.m_extensions->canFetchAccountAvatar(extensionId, connectionId, artworkRef))
            : (m_core.m_extensions != nullptr
               && !extensionId.isEmpty()
               && (!artworkRef.isEmpty() || allowMediaItemFetch)
               && m_core.m_extensions->canFetchTrackArtwork(extensionId, connectionId));
        const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;

        if (isAccountAvatar && !extFetchable) {
            return buildArtworkMissReply(QStringLiteral("transient_missing"), false, {});
        }

        if (!forceCheck && !extensionId.isEmpty()) {
            const auto request = coverRequest(extensionId, subjectConnectionId, subjectUri,
                                              artworkRef, sha256, subjectProvisional);
            auto *store = ensureArtworkStore();
            const auto choice = store->selectExtension(request, tier, allowNowPlaying1024);
            if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                store->backfillExtension(request, choice);
                const auto &probe = choice.probe;
                const std::pair<std::string, int> touch{probe.contentId, probe.tier};
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touch, 1), true);
                reconcileExtensionArtwork(subjectUri, subjectConnectionId, probe.contentId);
                if (hasLiveCatalogueHandle && !probe.provisional && !subjectProvisional) {
                    ArtworkSyncItem item;
                    item.routeId = matchedRouteId;
                    item.artworkHandle = matchedHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.tier = probe.tier;
                    item.priority = priority;
                    item.extensionId = extensionId;
                    item.connectionId = connectionId;
                    item.subjectUri = subjectUri;
                    item.subjectConnectionId = subjectConnectionId;
                    item.artworkRef = artworkRef;
                    item.version = version;
                    recoverArtworkOriginal(item, probe);
                }
                return makeReadyFromProbe(probe, corePaletteHex, corePlaceholderHex);
            }
        }
        if ((!forceCheck || !extFetchable) && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
            const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                /*hintsOnly=*/false, /*allowLowerTierFallback=*/!extFetchable);
            corePaletteHex = coreLookup.paletteHex;
            corePlaceholderHex = coreLookup.placeholderHex;
            coreContentId = coreLookup.contentId;
            if (coreLookup.warmHit.hit) {
                const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
            }
        }

        if (extensionId.isEmpty() || (artworkRef.isEmpty() && mediaItem.isEmpty())) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        if (m_core.m_extensions == nullptr || (artworkRef.isEmpty() && !extFetchable)) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const QString effectiveNegRef = !artworkRef.isEmpty()
            ? artworkRef
            : (QStringLiteral("item:") + mediaItem);
        const QString negKey = extensionArtworkNegativeKey(extensionId, connectionId, effectiveNegRef, sha256, tier);
        if (forceCheck) {
            m_extensionArtworkMisses.remove(negKey);
        } else if (m_extensionArtworkMisses.contains(negKey)) {
            return attachCoreHints(
                buildArtworkMissReply(QStringLiteral("definitive_missing"), isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        PendingExtensionArtworkRequest req{
            extensionId, connectionId, artworkRef, sha256,
            matchedRouteId, matchedHandle, matchedSerial, matchedDetail,
            tier, allowNowPlaying1024, priority, negKey,
            delivery, forceCheck, isCurrentTrack, currentIdentity, std::move(reply),
            0, {}, recordingId, releaseId, listingId, corePaletteHex, corePlaceholderHex,
            subjectUri, mediaItem, subjectConnectionId, subjectProvisional,
        };
        req.isAccountAvatar = isAccountAvatar;
        req.version = version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = artworkTransport(extensionId);
        req.requestedRef = artworkRef;
        req.requestedProvisional = subjectProvisional;
        resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        return {};
    }

    return makeError(QStringLiteral("artwork-resolve \"source\" must be local, extension, current, or core"),
                     QStringLiteral("invalid-request"));
}

const ExtensionCatalogue::Item *RuntimeIpcV2::CatalogueRouteState::artworkItem(const QString &handle, bool detail) const
{
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result || handle.isEmpty()) return nullptr;
    const auto matches = [&](const ExtensionCatalogue::Item &item) {
        return item.artwork && item.artwork->handle == handle;
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content); root && matches(*root))
        return root;
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    const auto match = std::ranges::find_if(items, matches);
    return match == items.cend() ? nullptr : &*match;
}

const ExtensionCatalogue::Artwork *RuntimeIpcV2::CatalogueRouteState::artwork(const QString &handle, bool detail) const
{
    const auto *item = artworkItem(handle, detail);
    return item && item->artwork ? &*item->artwork : nullptr;
}

void RuntimeIpcV2::CatalogueRouteState::rebuildArtworkMeta(bool detail)
{
    auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    map.clear();
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result) return;
    const QString extId = !result->session.extension.isEmpty() ? result->session.extension : extensionId;
    const QString sessionConnId = result->session.connection.id;
    const auto recordItem = [&](const ExtensionCatalogue::Item &item) {
        if (!item.artwork || item.artwork->handle.isEmpty()) return;
        CatalogueArtworkMeta meta;
        meta.subjectProvisional = item.artwork->provisional;
        if (item.isTrackLike() && !item.isBatchWrapper()) {
            const QString bareItem = (item.listing && !item.listing->source.ref.key.isEmpty())
                ? item.listing->source.ref.key
                : item.source.ref.key;
            if (!bareItem.isEmpty()) {
                const QString uri = MediaRef{extId, bareItem}.toUri();
                if (!uri.isEmpty()) {
                    meta.subjectUri = uri;
                    meta.mediaItem = bareItem;
                }
            }
        }
        const bool isPublic = item.source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && (!item.listing || item.listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
        meta.subjectConnectionId = isPublic ? QString{} : sessionConnId;
        map.insert(item.artwork->handle, std::move(meta));
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content)) {
        recordItem(*root);
    }
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    for (const auto &item : items) recordItem(item);
}

RuntimeIpcV2::CatalogueRouteState::CatalogueArtworkMeta
RuntimeIpcV2::CatalogueRouteState::artworkMeta(const QString &handle, bool detail) const
{
    if (handle.isEmpty()) return {};
    const auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    if (const auto it = map.constFind(handle); it != map.cend()) {
        return it.value();
    }
    const auto *item = artworkItem(handle, detail);
    if (!item || !item->artwork) return {};
    const auto &result = detail ? lastDetailResult : lastPageResult;
    const QString extId = (result && !result->session.extension.isEmpty()) ? result->session.extension : extensionId;
    const QString sessionConnId = result ? result->session.connection.id : QString{};
    CatalogueArtworkMeta meta;
    meta.subjectProvisional = item->artwork->provisional;
    if (item->isTrackLike() && !item->isBatchWrapper()) {
        const QString bareItem = (item->listing && !item->listing->source.ref.key.isEmpty())
            ? item->listing->source.ref.key
            : item->source.ref.key;
        if (!bareItem.isEmpty()) {
            const QString uri = MediaRef{extId, bareItem}.toUri();
            if (!uri.isEmpty()) {
                meta.subjectUri = uri;
                meta.mediaItem = bareItem;
            }
        }
    }
    const bool isPublic = item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
        && (!item->listing || item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
    meta.subjectConnectionId = isPublic ? QString{} : sessionConnId;
    return meta;
}

RuntimeIpcV2::Version RuntimeIpcV2::artworkVersion(
    const QString &extension, const QString &owner, const QString &subject,
    const QString &ref, const QString &sha, bool provisional, bool force)
{
    if (extension.isEmpty() || (subject.isEmpty() && ref.isEmpty())) return {};
    // Keep only live requests, including outstanding legacy resolve callbacks.
    auto &weak = m_artworkVersions[{extension, owner, subject, subject.isEmpty() ? ref : QString{}}];
    const auto previous = weak.lock();
    const bool same = previous && previous->ref == ref && previous->sha == sha
        && previous->provisional == provisional;
    if (!force && same) return previous;
    auto version = std::make_shared<ArtworkVersion>(ref, sha, provisional);
    if (previous) {
        previous->current = false;
        if (same) version->withdrawn = previous->withdrawn;
        else version->withdrawn.emplace(previous->ref, previous->sha, previous->provisional);
    }
    weak = version;
    return version;
}

QString RuntimeIpcV2::artworkTransport(const QString &extension) const
{
    if (const auto routing = m_core.serviceRouting()) {
        if (const auto entry = routing->extension(extension)) return entry->activeConnectionId;
    }
    return {};
}

bool RuntimeIpcV2::artworkConsumerCurrent(quint64 clientId, const ArtworkSyncItem &item) const
{
    if (item.isCurrentTrack && (!m_core.m_player
        || artworkKeyForTrack(m_core.m_player->currentTrack()) != item.currentTrackIdentity)) return false;
    if (item.source != QLatin1String("extension")) return true;
    if (item.isAccountAvatar
        && (!m_core.m_extensions
            || !m_core.m_extensions->canFetchAccountAvatar(item.extensionId, item.connectionId, item.artworkRef))) {
        return false;
    }
    if ((item.version && !item.version->current) || item.transport != artworkTransport(item.extensionId)) return false;
    if (item.routeId.isEmpty()) return true;
    const auto route = m_catalogueRoutes.constFind(item.routeId);
    if (route == m_catalogueRoutes.cend() || route->clientId != clientId || !route->lastSession
        || route->extensionId != item.extensionId || route->lastSession->connection.id != item.connectionId
        || !m_core.m_extensions || !m_core.m_extensions->hasCatalogueRoute(item.routeId)) return false;
    const auto *art = route->artwork(item.artworkHandle, item.catalogueDetail);
    if (!art || art->ref != item.artworkRef) return false;
    const auto meta = route->artworkMeta(item.artworkHandle, item.catalogueDetail);
    return meta.subjectConnectionId == item.subjectConnectionId && meta.subjectUri == item.subjectUri
        && meta.subjectProvisional == item.subjectProvisional;
}

bool RuntimeIpcV2::checkArtworkRequest(PendingExtensionArtworkRequest &req)
{
    if (req.flight && !req.flight->wanted) return false;
    if (req.flight) {
        bool live = false;
        for (auto client = m_artworkSyncClients.cbegin(); client != m_artworkSyncClients.cend() && !live; ++client) {
            live = std::ranges::any_of(client->desired, [&](const auto &entry) {
                return entry.flight == req.flight && artworkConsumerCurrent(client.key(), entry.item);
            });
        }
        if (!live) {
            if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
            return false;
        }
    }
    if (req.epoch != m_artworkEvidenceEpoch || (req.version && !req.version->current)
        || req.transport != artworkTransport(req.extensionId)
        || (req.isCurrentTrack && (!m_core.m_player
            || req.currentTrackIdentity != artworkKeyForTrack(m_core.m_player->currentTrack())))) {
        if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
        return false;
    }
    return refreshCatalogueArtwork(req);
}

bool RuntimeIpcV2::refreshCatalogueArtwork(PendingExtensionArtworkRequest &req)
{
    if (req.routeId.isEmpty()) return true;
    const auto route = m_catalogueRoutes.constFind(req.routeId);
    const auto *art = route == m_catalogueRoutes.cend() ? nullptr
        : route->artwork(req.artworkHandle, req.catalogueDetail);
    if (art && route->lastSession && m_core.m_extensions
        && route->extensionId == req.extensionId && route->lastSession->connection.id == req.connectionId
        && m_core.m_extensions->hasCatalogueRoute(req.routeId) && art->ref == req.requestedRef) {
        req.catalogueSerial = req.catalogueDetail ? route->lastDetailSerial : route->lastPageSerial;
        return true;
    }
    if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
    return false;
}

void RuntimeIpcV2::resolveExtensionArtworkViaCatalogueOrHelper(PendingExtensionArtworkRequest req)
{
    if (!m_shuttingDown && m_core.m_extensions != nullptr
        && !req.routeId.isEmpty() && !req.artworkHandle.isEmpty()
        && req.catalogueSerial > 0
        && m_catalogueRoutes.contains(req.routeId)
        && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
        m_queuedCatalogueArtwork.push_back(std::move(req));
        pumpQueuedCatalogueArtwork();
        return;
    }
    resolveExtensionArtworkViaHelper(std::move(req));
}

void RuntimeIpcV2::pumpQueuedCatalogueArtwork()
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) return;
    constexpr int bulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
    std::stable_sort(m_queuedCatalogueArtwork.begin(), m_queuedCatalogueArtwork.end(),
                     [](const auto &a, const auto &b) { return a.priority < b.priority; });
    qsizetype idx = 0;
    while (idx < m_queuedCatalogueArtwork.size()
           && m_activeCatalogueArtwork.size() < ExtensionArtwork::maxPending) {
        const bool isPrefetch = (m_queuedCatalogueArtwork.at(idx).priority == muzaiten::artwork::Priority::Prefetch);
        if (isPrefetch && m_activeCatalogueArtwork.size() >= bulkLimit) {
            ++idx;
            continue;
        }
        PendingExtensionArtworkRequest req = std::move(m_queuedCatalogueArtwork[idx]);
        m_queuedCatalogueArtwork.removeAt(idx);
        if (!checkArtworkRequest(req)) continue;
        markArtworkDispatch(req.flight);
        const quint64 token = m_nextArtworkToken++;
        ExtensionArtwork::RouteRequest routeReq{
            req.routeId,
            req.artworkHandle,
            req.catalogueSerial,
            token,
            req.catalogueDetail,
            ExtensionArtwork::Size::Detail,
            std::nullopt,
            req.tier,
        };
        m_activeCatalogueArtwork.insert(token, std::move(req));
        m_core.m_extensions->requestCatalogueArtwork(std::move(routeReq));
    }
}

void RuntimeIpcV2::failCatalogueArtworkForRoute(const QString &routeId)
{
    if (routeId.isEmpty()) return;
    // If the dispatching route closes, unaffected peers retry on their own route.
    const auto retire = [&](PendingExtensionArtworkRequest &req) {
        if (req.flight) {
            for (auto &client : m_artworkSyncClients) {
                for (auto &entry : client.desired) {
                    if (entry.flight != req.flight || entry.item.routeId == routeId) continue;
                    entry.flight.reset();
                    entry.admitted = false;
                    entry.dispatchUs = 0;
                }
            }
        }
        if (req.reply) req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
    };
    QVector<PendingExtensionArtworkRequest> remaining;
    remaining.reserve(m_queuedCatalogueArtwork.size());
    for (auto &req : m_queuedCatalogueArtwork) {
        if (req.routeId == routeId) {
            retire(req);
        } else {
            remaining.push_back(std::move(req));
        }
    }
    m_queuedCatalogueArtwork = std::move(remaining);

    for (auto it = m_activeCatalogueArtwork.begin(); it != m_activeCatalogueArtwork.end(); ) {
        if (it.value().routeId == routeId) {
            auto req = std::move(it.value());
            it = m_activeCatalogueArtwork.erase(it);
            retire(req);
        } else {
            ++it;
        }
    }
    if (!m_queuedCatalogueArtwork.isEmpty()) {
        QTimer::singleShot(0, this, &RuntimeIpcV2::pumpQueuedCatalogueArtwork);
    }
}

void RuntimeIpcV2::ingestExtensionArtworkBytes(PendingExtensionArtworkRequest req,
                                               std::vector<std::uint8_t> encodedBytes,
                                               const QString &verifiedSha256Hex)
{
    if (m_shuttingDown || !req.reply) return;
    if (encodedBytes.empty()) {
        req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
        return;
    }

    const QPointer<RuntimeIpcV2> guard(this);
    const bool readBytes = (req.delivery == QLatin1String("base64"));
    auto sharedReq = std::make_shared<PendingExtensionArtworkRequest>(std::move(req));
    const std::string shaStd = verifiedSha256Hex.toUtf8().toStdString();
    const std::string ingestDedupKey = muzaiten::artwork::ArtworkStore::extensionIngestJobKey(shaStd, sharedReq->tier);
    const bool trackLegacy = (sharedReq->syncClientId == 0 && !ingestDedupKey.empty());
    if (trackLegacy) {
        trackLegacyArtworkDedupKey(ingestDedupKey);
    } else if (sharedReq->flight) {
        sharedReq->flight->ingestDedupKey = ingestDedupKey;
    }
    const auto rawForSigning = retainArtworkOriginal(*sharedReq, encodedBytes);
    const qint64 encodedSize = static_cast<qint64>(encodedBytes.size());
    const muzaiten::artwork::JobId ingestJobId = ensureArtworkStore()->ingestExtensionBytesAsync(
        // The worker may finish after its consumer has gone. Stage bytes only.
        {}, {}, {}, std::move(encodedBytes),
        shaStd,
        sharedReq->tier, sharedReq->allowNowPlaying1024, sharedReq->priority, readBytes,
        [guard, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize](muzaiten::artwork::ResolveResult res) mutable {
            if (!guard) return;
            QMetaObject::invokeMethod(
                guard.data(),
                [guard, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize, res = std::move(res)]() mutable {
                    if (!guard) return;
                    if (trackLegacy) guard->releaseLegacyArtworkDedupKey(ingestDedupKey);
                    if (guard->m_shuttingDown || !sharedReq->reply || !guard->checkArtworkRequest(*sharedReq)) return;
                    if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                        auto &accepted = *sharedReq;
                        if (accepted.version && accepted.version->publishedTier > accepted.tier) {
                            accepted.reply(guard->buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
                            return;
                        }
                        if (accepted.version) accepted.version->publishedTier = accepted.tier;
                        guard->m_extensionArtworkMisses.remove(accepted.negativeCacheKey);
                        guard->ensureArtworkStore()->publishExtension(
                            {accepted.extensionId.toStdString(), accepted.subjectConnectionId.toStdString(),
                             accepted.subjectUri.toStdString(), accepted.artworkRef.toStdString(), {}, accepted.subjectProvisional},
                            res.contentId, std::clamp(accepted.tier, 256, 1200), accepted.forceCheck);
                        if (!accepted.subjectUri.isEmpty() && !accepted.artworkRef.isEmpty()
                            && (accepted.artworkRef != accepted.requestedRef || accepted.subjectProvisional != accepted.requestedProvisional)) {
                            guard->m_core.healExtensionTrackArtworkRef(
                                accepted.subjectUri, accepted.extensionId, accepted.subjectConnectionId, accepted.artworkRef,
                                {}, accepted.subjectProvisional, accepted.requestedRef, accepted.subjectConnectionId.isEmpty());
                        }
                        if (guard->m_telemetry.enabled()) {
                            muzaiten::runtime::ArtworkTelemetryEvent ev;
                            ev.event = QStringLiteral("ingest");
                            ev.subjectKey = !sharedReq->syncKey.isEmpty()
                                ? sharedReq->syncKey
                                : sharedReq->artworkRef;
                            ev.verdict = QStringLiteral("ready");
                            ev.reasonCode = QStringLiteral("ready_direct_ext_alias");
                            ev.source = QStringLiteral("extension");
                            ev.extensionId = sharedReq->extensionId;
                            ev.accountHash = guard->m_telemetry.hashAccountId(sharedReq->connectionId);
                            ev.tier = sharedReq->tier;
                            ev.deliveredTier = res.tier;
                            ev.forceCheck = sharedReq->forceCheck;
                            ev.bytes = encodedSize;
                            ev.clientId = static_cast<qint64>(sharedReq->syncClientId);
                            guard->m_telemetry.emitEvent(std::move(ev));
                        }
                        QString cacheKey;
                        QString materializedPath;
                        QJsonObject payload = guard->buildArtworkStoreReply(
                            res, sharedReq->delivery, sharedReq->isCurrentTrack,
                            sharedReq->currentTrackIdentity, &cacheKey, &materializedPath);
                        if (!sharedReq->corePaletteHex.isEmpty()) {
                            payload.insert(QStringLiteral("palette"), sharedReq->corePaletteHex);
                        }
                        if (!sharedReq->corePlaceholderHex.isEmpty()) {
                            payload.insert(QStringLiteral("placeholder"), sharedReq->corePlaceholderHex);
                        }
                        sharedReq->reply(payload);
                        if (sharedReq->syncClientId == 0 && !payload.contains(QStringLiteral("error")) && res.newlyMaterialized) {
                            guard->publishArtworkUpdatedEvent(
                                cacheKey, materializedPath, /*invalidated=*/false,
                                QString::fromStdString(res.contentId), res.tier);
                        }
                        guard->acceptExtensionArtwork(*sharedReq, res.contentId, rawForSigning);
                        return;
                    }
                    const QString missStatus = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                        ? QStringLiteral("superseded")
                        : QStringLiteral("transient_missing");
                    if (guard->m_telemetry.enabled()) {
                        muzaiten::runtime::ArtworkTelemetryEvent ev;
                        ev.event = QStringLiteral("ingest");
                        ev.subjectKey = !sharedReq->syncKey.isEmpty()
                            ? sharedReq->syncKey
                            : sharedReq->artworkRef;
                        ev.verdict = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                            ? QStringLiteral("superseded")
                            : QStringLiteral("fallback");
                        ev.reasonCode = QStringLiteral("miss_not_in_store_fetchable");
                        ev.source = QStringLiteral("extension");
                        ev.extensionId = sharedReq->extensionId;
                        ev.accountHash = guard->m_telemetry.hashAccountId(sharedReq->connectionId);
                        ev.tier = sharedReq->tier;
                        ev.forceCheck = sharedReq->forceCheck;
                        ev.bytes = encodedSize;
                        ev.clientId = static_cast<qint64>(sharedReq->syncClientId);
                        guard->m_telemetry.emitEvent(std::move(ev));
                    }
                    QJsonObject missPayload = guard->buildArtworkMissReply(missStatus, false, {});
                    if (!sharedReq->corePaletteHex.isEmpty()) {
                        missPayload.insert(QStringLiteral("palette"), sharedReq->corePaletteHex);
                    }
                    if (!sharedReq->corePlaceholderHex.isEmpty()) {
                        missPayload.insert(QStringLiteral("placeholder"), sharedReq->corePlaceholderHex);
                    }
                    sharedReq->reply(missPayload);
                },
                Qt::QueuedConnection);
        });
    if (sharedReq->flight) sharedReq->flight->storeJobId = ingestJobId;
}

void RuntimeIpcV2::onCatalogueArtworkUpdated(ExtensionArtwork::RouteImage update)
{
    if (update.token == 0) {
        failCatalogueArtworkForRoute(update.route);
        return;
    }
    auto it = m_activeCatalogueArtwork.find(update.token);
    if (it == m_activeCatalogueArtwork.end()) return;
    if (it->routeId != update.route) return;
    auto req = std::move(it.value());
    m_activeCatalogueArtwork.erase(it);
    if (!m_queuedCatalogueArtwork.isEmpty()) {
        QTimer::singleShot(0, this, &RuntimeIpcV2::pumpQueuedCatalogueArtwork);
    }
    if (m_shuttingDown || !req.reply || !checkArtworkRequest(req)) return;

    if (!req.evidenceDigest.empty()) {
        // A recovery is evidence-only. Never publish aliases, fall through
        // to a second fetch or sign a replacement for the displayed image.
        if (update.encoded.isEmpty() || update.provisional
            || (!update.resolvedRef.isEmpty() && update.resolvedRef != req.requestedRef)) return;
        const auto actual = QCryptographicHash::hash(update.encoded, QCryptographicHash::Sha256).toHex();
        if (actual.toStdString() != req.evidenceDigest) return;
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(update.encoded.constData());
        const std::vector<std::uint8_t> original(bytes, bytes + update.encoded.size());
        acceptExtensionArtwork(req, req.evidenceDigest, retainArtworkOriginal(req, original));
        return;
    }
    if (update.encoded.isEmpty()) {
        const auto flight = req.flight;
        const auto request = resolveExtensionArtworkViaHelper(std::move(req));
        if (flight) flight->extTrackRequestId = request;
        return;
    }

    std::vector<std::uint8_t> raw(static_cast<std::size_t>(update.encoded.size()));
    std::memcpy(raw.data(), update.encoded.constData(), raw.size());
    const QString shaHex = (update.sha256.size() == 32)
        ? QString::fromLatin1(update.sha256.toHex())
        : (req.tier > 0 && req.tier < 1200 ? QString{} : req.sha256);
    const QString effectiveRef = !update.resolvedRef.isEmpty() ? update.resolvedRef : req.artworkRef;
    const bool effectiveProvisional = update.provisional
        || (req.subjectProvisional && effectiveRef == req.artworkRef);
    req.artworkRef = effectiveRef;
    req.subjectProvisional = effectiveProvisional;
    ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
}

Async::RequestId RuntimeIpcV2::resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req)
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) {
        if (req.reply) {
            req.reply(buildArtworkMissReply(QStringLiteral("transient_missing"), false, {}));
        }
        return 0;
    }
    const QPointer<RuntimeIpcV2> guard(this);
    const quint64 generation = m_artworkGeneration;
    const QString extId = req.extensionId;
    const QString connId = req.connectionId;
    const QString artRef = req.artworkRef;
    const QString mediaItem = req.mediaItem;
    const QString sha256 = req.sha256;
    const int tier = req.tier;
    const bool highPriority = (req.priority == muzaiten::artwork::Priority::Critical || req.isCurrentTrack);
    const bool isAccountAvatar = req.isAccountAvatar;
    markArtworkDispatch(req.flight);
    auto onVerified = [guard, generation, req = std::move(req)](ExtensionArtwork::VerifiedBytes verified, QString errorCode) mutable {
            if (!guard || guard->m_shuttingDown || !req.reply) return;
            if (!guard->checkArtworkRequest(req)) return;
            if (verified.encoded.isEmpty()) {
                if (errorCode == QLatin1String("superseded")) {
                    req.reply(guard->buildArtworkMissReply(QStringLiteral("superseded"), false, {}));
                    return;
                }
                const bool deadRefError = (errorCode == QLatin1String("unknown_item")
                                           || errorCode == QLatin1String("not_found")
                                           || errorCode == QLatin1String("not-found")
                                           || errorCode == QLatin1String("no_artwork"));
                if (deadRefError && !req.isAccountAvatar && !req.subjectUri.isEmpty() && !req.artworkRef.isEmpty()
                    && generation == guard->m_artworkGeneration) {
                    guard->m_core.markExtensionTrackArtworkRefDead(
                        req.subjectUri, req.extensionId, req.subjectConnectionId, req.artworkRef);
                }
                const bool definitive = (errorCode == QLatin1String("not_found")
                                         || errorCode == QLatin1String("not-found")
                                         || errorCode == QLatin1String("no_artwork")
                                         || errorCode == QLatin1String("invalid_ref"));
                if (definitive && generation == guard->m_artworkGeneration) {
                    guard->rememberExtensionArtworkMiss(req.negativeCacheKey);
                }
                req.reply(guard->buildArtworkMissReply(
                    definitive ? QStringLiteral("definitive_missing") : QStringLiteral("transient_missing"),
                    req.isCurrentTrack && generation == guard->m_artworkGeneration,
                    req.currentTrackIdentity));
                return;
            }
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(verified.encoded.size()));
            std::memcpy(raw.data(), verified.encoded.constData(), raw.size());
            const QString shaHex = (verified.sha256.size() == 32)
                ? QString::fromLatin1(verified.sha256.toHex())
                : (req.tier > 0 && req.tier < 1200 ? QString{} : req.sha256);
            const QString effectiveRef = !verified.resolvedRef.isEmpty() ? verified.resolvedRef : req.artworkRef;
            const bool effectiveProvisional = verified.provisional
                || (req.subjectProvisional && effectiveRef == req.artworkRef);
            req.artworkRef = effectiveRef;
            req.subjectProvisional = effectiveProvisional;
            guard->ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
        };
    if (isAccountAvatar) {
        return m_core.m_extensions->requestAccountAvatarBytes(
            extId, connId, artRef, std::move(onVerified), sha256, tier, highPriority);
    }
    return m_core.m_extensions->requestTrackArtworkBytes(
        extId, connId, artRef, std::move(onVerified), sha256, tier, highPriority, mediaItem);
}

void RuntimeIpcV2::trackLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    m_legacyArtworkDedupCounts[QString::fromStdString(dedupKey)] += 1;
}

void RuntimeIpcV2::releaseLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    const QString qk = QString::fromStdString(dedupKey);
    auto it = m_legacyArtworkDedupCounts.find(qk);
    if (it == m_legacyArtworkDedupCounts.end()) return;
    if (--it.value() <= 0) {
        m_legacyArtworkDedupCounts.erase(it);
    }
}

bool RuntimeIpcV2::DesiredArtworkEntry::sameDemand(const ArtworkSyncItem &next) const
{
    return item.source == next.source && item.tier == next.tier
        && item.directory == next.directory && item.filePath == next.filePath
        && item.extensionId == next.extensionId && item.connectionId == next.connectionId
        && item.transport == next.transport && item.version == next.version
        && item.subjectUri == next.subjectUri && item.subjectConnectionId == next.subjectConnectionId
        && item.mediaItem == next.mediaItem && item.artworkRef == next.artworkRef && item.sha256 == next.sha256
        && item.subjectProvisional == next.subjectProvisional
        && item.isCurrentTrack == next.isCurrentTrack && item.currentTrackIdentity == next.currentTrackIdentity
        && item.recordingId == next.recordingId && item.releaseId == next.releaseId
        && item.listingId == next.listingId && item.preferRelease == next.preferRelease
        && item.isCoreFallbackLocal == next.isCoreFallbackLocal && item.forceCheck == next.forceCheck;
}

bool RuntimeIpcV2::hasPendingOrActiveHighPriorityArtworkSync() const
{
    for (auto it = m_artworkSyncClients.cbegin(); it != m_artworkSyncClients.cend(); ++it) {
        for (auto eit = it->desired.cbegin(); eit != it->desired.cend(); ++eit) {
            if (eit->item.resident || eit->completed) continue;
            if (eit->item.priority == muzaiten::artwork::Priority::Critical
                || eit->item.priority == muzaiten::artwork::Priority::Viewport) {
                return true;
            }
        }
    }
    return false;
}

void RuntimeIpcV2::syncArtworkSyncDwellTimer(qint64 delayMs)
{
    if (m_shuttingDown || delayMs <= 0) {
        if (m_artworkSyncDwellTimer) m_artworkSyncDwellTimer->stop();
        return;
    }
    if (!m_artworkSyncDwellTimer) {
        m_artworkSyncDwellTimer = new QTimer(this);
        m_artworkSyncDwellTimer->setSingleShot(true);
        connect(m_artworkSyncDwellTimer, &QTimer::timeout, this, &RuntimeIpcV2::pumpArtworkSyncAdmissions);
    }
    m_artworkSyncDwellTimer->start(static_cast<int>(delayMs));
}

void RuntimeIpcV2::markArtworkDispatch(const Flight &flight)
{
    if (!flight || !m_telemetry.enabled()) return;
    const auto now = m_telemetry.monotonicUs();
    for (auto &client : m_artworkSyncClients) {
        for (auto &entry : client.desired) {
            if (entry.flight == flight && !entry.dispatchUs) entry.dispatchUs = now;
        }
    }
}

void RuntimeIpcV2::enqueueArtworkReadyItem(quint64 clientId, QJsonObject item)
{
    if (m_shuttingDown || clientId == 0) return;
    auto clientIt = m_artworkSyncClients.find(clientId);
    if (clientIt == m_artworkSyncClients.end()) return;

    const QString key = item.value(QStringLiteral("key")).toString();
    const auto entry = clientIt->desired.constFind(key);
    if (entry != clientIt->desired.cend() && entry->item.generation >= 0) {
        item.insert(QStringLiteral("generation"), entry->item.generation);
    }
    bool replaced = false;
    if (!key.isEmpty()) {
        for (auto &existing : clientIt->readyQueue) {
            if (existing.value(QStringLiteral("key")).toString() == key) {
                existing = std::move(item);
                replaced = true;
                break;
            }
        }
    }
    if (!replaced) {
        constexpr qsizetype kMaxArtworkReadyQueue = 4096;
        while (clientIt->readyQueue.size() >= kMaxArtworkReadyQueue) {
            const QString evictedKey = clientIt->readyQueue.front().value(QStringLiteral("key")).toString();
            clientIt->readyQueue.removeFirst();
            if (!evictedKey.isEmpty()) {
                if (auto desiredIt = clientIt->desired.find(evictedKey); desiredIt != clientIt->desired.end()) {
                    desiredIt->completed = false;
                }
            }
        }
        clientIt->readyQueue.push_back(std::move(item));
    }

    if (m_artworkReadyCoalesceTimer == nullptr) {
        m_artworkReadyCoalesceTimer = new QTimer(this);
        m_artworkReadyCoalesceTimer->setSingleShot(true);
        m_artworkReadyCoalesceTimer->setInterval(kArtworkReadyCoalesceMs);
        connect(m_artworkReadyCoalesceTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushArtworkReadyQueues);
    }
    if (!m_artworkReadyCoalesceTimer->isActive()) {
        m_artworkReadyCoalesceTimer->start(kArtworkReadyCoalesceMs);
    }
}

void RuntimeIpcV2::onClientOutboundDrained(quint64 clientId)
{
    if (m_shuttingDown || m_flushingArtworkReadyQueues || clientId == 0) return;
    const auto it = m_artworkSyncClients.constFind(clientId);
    if (it != m_artworkSyncClients.cend() && it->readyQueueBackpressured && !it->readyQueue.isEmpty()) {
        flushArtworkReadyQueues();
    }
}

void RuntimeIpcV2::flushArtworkReadyQueues()
{
    if (m_shuttingDown || m_core.m_ipc == nullptr || m_flushingArtworkReadyQueues) return;
    m_flushingArtworkReadyQueues = true;
    const auto resetFlushing = qScopeGuard([this] { m_flushingArtworkReadyQueues = false; });
    bool anyPending = false;
    for (auto it = m_artworkSyncClients.begin(); it != m_artworkSyncClients.end(); ++it) {
        auto &queue = it->readyQueue;
        if (queue.isEmpty()) {
            it->readyQueueBackpressured = false;
            continue;
        }
        it->readyQueueBackpressured = false;
        qsizetype offset = 0;
        while (offset < queue.size()) {
            QJsonArray batch;
            QVector<muzaiten::runtime::ArtworkTelemetryEvent> deliveryEvents;
            const qsizetype end = std::min(queue.size(), offset + kArtworkReadyMaxBatch);
            for (qsizetype i = offset; i < end; ++i) {
                auto result = queue.at(i);
                const auto entry = it->desired.constFind(result.value(QStringLiteral("key")).toString());
                if (entry != it->desired.cend()) {
                    if (!entry->completed) continue;
                    // Recheck ownership at the coalescing boundary. A retired
                    // descriptor still needs a terminal reply without pixels.
                    if (!artworkConsumerCurrent(it.key(), entry->item)) {
                        result = buildArtworkSyncResultObject(entry->item.key, QStringLiteral("superseded"),
                                                              {}, {}, 0, true, std::nullopt);
                        if (entry->item.generation >= 0)
                            result.insert(QStringLiteral("generation"), entry->item.generation);
                    }
                    if (m_telemetry.enabled() && entry->demandUs > 0 && entry->admissionUs >= entry->demandUs
                        && entry->dispatchUs >= entry->admissionUs) {
                        const auto now = m_telemetry.monotonicUs();
                        if (now >= entry->dispatchUs) {
                            muzaiten::runtime::ArtworkTelemetryEvent timing;
                            timing.event = QStringLiteral("delivery");
                            timing.verdict = result.value(QStringLiteral("status")).toString();
                            timing.tier = entry->item.tier;
                            timing.waitUs = entry->admissionUs - entry->demandUs;
                            timing.dispatchUs = entry->dispatchUs - entry->admissionUs;
                            timing.readyUs = now - entry->dispatchUs;
                            deliveryEvents.push_back(std::move(timing));
                        }
                    }
                } else if (result.value(QStringLiteral("status")) != QLatin1String("superseded")) {
                    continue;
                }
                batch.append(result);
            }
            if (batch.isEmpty()) {
                offset = end;
                continue;
            }
            const bool sent = m_core.m_ipc->sendEventToClient(it.key(), {
                {QStringLiteral("type"), QStringLiteral("artwork-ready")},
                {QStringLiteral("items"), batch},
            });
            if (!sent) {
                // Keep unsent items queued and retry once outbound socket space drains.
                it->readyQueueBackpressured = true;
                anyPending = true;
                break;
            }
            offset = end;
            if (m_telemetry.enabled()) {
                for (auto &timing : deliveryEvents) {
                    m_telemetry.emitEvent(std::move(timing));
                }
                muzaiten::runtime::ArtworkTelemetryEvent ev;
                ev.event = QStringLiteral("ready_flush");
                ev.subjectKey = batch.size() == 1
                    ? batch.at(0).toObject().value(QStringLiteral("key")).toString()
                    : QStringLiteral("batch:%1").arg(batch.size());
                ev.verdict = QStringLiteral("ready");
                ev.reasonCode = QStringLiteral("ready_flush_batch");
                ev.batchCount = static_cast<int>(batch.size());
                ev.clientId = static_cast<qint64>(it.key());
                m_telemetry.emitEvent(std::move(ev));
            }
        }
        if (offset >= queue.size()) {
            queue.clear();
        } else if (offset > 0) {
            queue.erase(queue.begin(), queue.begin() + offset);
        }
    }
    if (anyPending) {
        if (m_artworkReadyCoalesceTimer == nullptr) {
            m_artworkReadyCoalesceTimer = new QTimer(this);
            m_artworkReadyCoalesceTimer->setSingleShot(true);
            connect(m_artworkReadyCoalesceTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushArtworkReadyQueues);
        }
        if (!m_artworkReadyCoalesceTimer->isActive()) {
            m_artworkReadyCoalesceTimer->start(50);
        }
    }
}

void RuntimeIpcV2::onArtworkSyncJobCompleted(const Flight &flight, const QJsonObject &resultItem)
{
    if (m_shuttingDown || !flight || !flight->wanted) return;
    flight->wanted = false;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        for (auto &entry : client->desired) {
            if (entry.flight != flight) continue;
            entry.admitted = false;
            entry.completed = true;
            entry.flight.reset();
            auto result = resultItem;
            result.insert(QStringLiteral("key"), entry.item.key);
            enqueueArtworkReadyItem(client.key(), std::move(result));
        }
    }
    // A route can fail synchronously inside the catalogue pump.
    QTimer::singleShot(0, this, &RuntimeIpcV2::pumpArtworkSyncAdmissions);
}

void RuntimeIpcV2::invalidateArtworkSync()
{
    QVector<Flight> dropped;
    for (auto &client : m_artworkSyncClients) {
        for (const auto &entry : std::as_const(client.desired)) {
            if (entry.flight) dropped.append(entry.flight);
        }
    }
    m_artworkSyncClients.clear();
    m_artworkVersions.clear();
    reconcileAllArtworkSyncQueues(dropped);
    syncArtworkSyncDwellTimer(0);
}

void RuntimeIpcV2::reconcileAllArtworkSyncQueues(const QVector<Flight> &droppedJobs)
{
    QSet<ArtworkFlight *> live;
    std::unordered_set<std::string> desiredStoreKeys;
    for (const auto &client : std::as_const(m_artworkSyncClients)) {
        for (const auto &entry : client.desired) {
            if (!entry.flight) continue;
            live.insert(entry.flight.get());
            if (!entry.item.storeDedupKey.empty()) desiredStoreKeys.insert(entry.item.storeDedupKey);
            if (!entry.flight->ingestDedupKey.empty()) desiredStoreKeys.insert(entry.flight->ingestDedupKey);
        }
    }
    for (auto it = m_legacyArtworkDedupCounts.cbegin(); it != m_legacyArtworkDedupCounts.cend(); ++it) {
        if (it.value() > 0) desiredStoreKeys.insert(it.key().toStdString());
    }
    for (const auto &flight : droppedJobs) {
        if (!flight || !flight->wanted || live.contains(flight.get())) continue;
        flight->wanted = false;
        if (flight->storeJobId && m_artworkStore) m_artworkStore->cancelJob(flight->storeJobId);
        if (flight->extTrackRequestId && m_core.m_extensions) {
            m_core.m_extensions->cancelQueuedTrackArtworkBytes(flight->extTrackRequestId);
        }
    }
    if (m_artworkStore) m_artworkStore->reconcileDesiredKeys(desiredStoreKeys, true);
    m_queuedCatalogueArtwork.removeIf([](const auto &req) { return req.flight && !req.flight->wanted; });
    for (auto &req : m_queuedCatalogueArtwork) {
        if (!req.flight) continue;
        req.priority = muzaiten::artwork::Priority::Prefetch;
        for (const auto &client : std::as_const(m_artworkSyncClients)) {
            for (const auto &entry : client.desired) {
                if (entry.flight == req.flight) req.priority = std::min(req.priority, entry.item.priority);
            }
        }
    }
    if (!m_queuedCatalogueArtwork.isEmpty()) pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::admitArtworkSyncEntry(quint64 clientId, DesiredArtworkEntry &entry)
{
    if (m_shuttingDown || entry.item.resident || entry.admitted || entry.completed) return;

    auto *store = ensureArtworkStore();
    const ArtworkSyncItem item = entry.item;

    // Fast re-probe: another tile or client may have warmed this rendition during the dwell window.
    if (!item.forceCheck) {
        if (item.source == QLatin1String("local")) {
            const auto probe = store->probeLocal(
                QFile::encodeName(item.directory).toStdString(),
                QFile::encodeName(item.filePath).toStdString(),
                item.tier, item.allowNowPlaying1024);
            if (probe.hit) {
                const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
                const QString contentId = QString::fromStdString(probe.contentId);
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, QStringLiteral("ready"), path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        } else if (item.source == QLatin1String("extension") && !item.extensionId.isEmpty()) {
            const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                              item.artworkRef, item.sha256, item.subjectProvisional);
            const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
            const auto &probe = choice.probe;
            if (probe.hit && !choice.needsValidation) {
                store->backfillExtension(request, choice);
                const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
                const QString contentId = QString::fromStdString(probe.contentId);
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), true);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, QStringLiteral("ready"), path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        }
    }

    entry.admitted = true;
    const auto flight = entry.flight = std::make_shared<ArtworkFlight>();
    if (m_telemetry.enabled()) {
        entry.admissionUs = m_telemetry.monotonicUs();
        muzaiten::runtime::ArtworkTelemetryEvent ev;
        ev.event = QStringLiteral("admit");
        ev.subjectKey = item.key;
        ev.verdict = QStringLiteral("pending");
        ev.reasonCode = QStringLiteral("ready_in_flight_pending");
        ev.source = item.source;
        ev.extensionId = item.extensionId;
        ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
        ev.tier = item.tier;
        ev.forceCheck = item.forceCheck;
        ev.metaCacheHit = item.metaCacheFilled;
        ev.coreFallback = item.isCoreFallbackLocal;
        ev.clientId = static_cast<qint64>(clientId);
        m_telemetry.emitEvent(std::move(ev));
    }
    const QPointer<RuntimeIpcV2> guard(this);
    const quint64 generation = m_artworkGeneration;

    if (item.source == QLatin1String("local")) {
        const QString key = item.key;
        const QString negKey = item.negativeCacheKey;
        const bool isCurrentTrack = item.isCurrentTrack;
        const QString currentIdentity = item.currentTrackIdentity;
        const QString originalFilePath = item.filePath;
        const std::string audioPathStd = QFile::encodeName(item.filePath).toStdString();
        const QString recordingId = item.recordingId;
        const QString releaseId = item.releaseId;
        const bool preferRelease = item.preferRelease;
        const int tier = item.tier;
        const bool allowNowPlaying1024 = item.allowNowPlaying1024;
        const auto priority = item.priority;
        const bool forceCheck = item.forceCheck;
        const bool isCoreFallbackLocal = item.isCoreFallbackLocal;
        const QString corePaletteHex = item.corePaletteHex;
        const QString corePlaceholderHex = item.corePlaceholderHex;
        markArtworkDispatch(flight);
        flight->storeJobId = store->resolveLocalAsync(
            QFile::encodeName(item.directory).toStdString(),
            audioPathStd,
            tier, allowNowPlaying1024, priority, forceCheck, /*readBytes=*/false,
            [guard, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
             originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
             allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
             corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!guard) return;
                QMetaObject::invokeMethod(
                    guard.data(),
                    [guard, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
                     originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
                     allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
                     corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        if (!guard || guard->m_shuttingDown || !flight->wanted) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            guard->m_localArtworkMisses.remove(negKey);
                            const QString path = QFile::decodeName(QByteArray::fromStdString(res.path));
                            const QString contentId = QString::fromStdString(res.contentId);
                            if (isCurrentTrack && generation == guard->m_artworkGeneration && guard->m_core.m_player
                                && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                guard->m_currentArtworkTrackIdentity = currentIdentity;
                                guard->m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(res.tier);
                                guard->m_currentArtworkPath = path;
                            }
                            guard->onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, QStringLiteral("ready"), path, contentId,
                                                             res.tier, res.opaque, res.avgRgb,
                                                             corePaletteHex, corePlaceholderHex));
                            if (generation == guard->m_artworkGeneration && !isCoreFallbackLocal)
                                guard->reconcileLocalArtwork({}, originalFilePath, res.contentId, tier, &res);
                            return;
                        }
                        if (res.status == muzaiten::artwork::ResolveStatus::Superseded) {
                            guard->onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == guard->m_artworkGeneration) {
                            guard->rememberLocalArtworkMiss(negKey);
                        }
                        QString pal = corePaletteHex;
                        QString ph = corePlaceholderHex;
                        QString fallbackContentId;
                        // Only after local decode completes definitive-missing may we fall back to Core.
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.isEmpty() || !releaseId.isEmpty())) {
                            const CoreArtworkLookup coreLookup = guard->resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.isEmpty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.isEmpty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.isEmpty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                guard->ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                const QString path = QFile::decodeName(QByteArray::fromStdString(coreLookup.warmHit.path));
                                const QString contentId = QString::fromStdString(coreLookup.warmHit.contentId);
                                if (isCurrentTrack && generation == guard->m_artworkGeneration && guard->m_core.m_player
                                    && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                    guard->m_currentArtworkTrackIdentity = currentIdentity;
                                    guard->m_currentArtworkKey = contentId + QLatin1Char('-')
                                        + QString::number(coreLookup.warmHit.tier);
                                    guard->m_currentArtworkPath = path;
                                }
                                guard->onArtworkSyncJobCompleted(
                                    flight,
                                    buildArtworkSyncResultObject(key, QStringLiteral("ready"), path, contentId,
                                                                 coreLookup.warmHit.tier, coreLookup.warmHit.opaque,
                                                                 coreLookup.warmHit.avgRgb, pal, ph));
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.isEmpty()
                                && coreLookup.fallbackLocalPath != originalFilePath) {
                                const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                                const QString fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!guard->localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    flight->ingestDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        QFile::encodeName(fbDir).toStdString(),
                                        QFile::encodeName(coreLookup.fallbackLocalPath).toStdString(), tier);
                                    const auto jobId = guard->ensureArtworkStore()->resolveLocalAsync(
                                        QFile::encodeName(fbDir).toStdString(),
                                        QFile::encodeName(coreLookup.fallbackLocalPath).toStdString(),
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, /*readBytes=*/false,
                                        [guard, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                         generation, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!guard) return;
                                            QMetaObject::invokeMethod(
                                                guard.data(),
                                                [guard, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                                 generation, pal, ph, fbRes = std::move(fbRes)]() mutable {
                                                    if (!guard || guard->m_shuttingDown || !flight->wanted) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        guard->m_localArtworkMisses.remove(fbNegKey);
                                                        const QString path = QFile::decodeName(QByteArray::fromStdString(fbRes.path));
                                                        const QString contentId = QString::fromStdString(fbRes.contentId);
                                                        if (isCurrentTrack && generation == guard->m_artworkGeneration
                                                            && guard->m_core.m_player
                                                            && currentIdentity == artworkKeyForTrack(guard->m_core.m_player->currentTrack())) {
                                                            guard->m_currentArtworkTrackIdentity = currentIdentity;
                                                            guard->m_currentArtworkKey = contentId + QLatin1Char('-')
                                                                + QString::number(fbRes.tier);
                                                            guard->m_currentArtworkPath = path;
                                                        }
                                                        guard->onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, QStringLiteral("ready"), path, contentId,
                                                                fbRes.tier, fbRes.opaque, fbRes.avgRgb, pal, ph));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Superseded) {
                                                        guard->onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == guard->m_artworkGeneration) {
                                                        guard->rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    guard->onArtworkSyncJobCompleted(
                                                        flight,
                                                        buildArtworkSyncResultObject(
                                                            key, QStringLiteral("definitive_missing"), {}, {}, 0, true, std::nullopt,
                                                            pal, ph));
                                                },
                                                Qt::QueuedConnection);
                                        });
                                    flight->storeJobId = jobId;
                                    return;
                                }
                            }
                        }
                        const QString status = definitive
                            ? QStringLiteral("definitive_missing")
                            : QStringLiteral("transient_missing");
                        guard->onArtworkSyncJobCompleted(
                            flight,
                            buildArtworkSyncResultObject(key, status, {}, fallbackContentId, 0, true, std::nullopt, pal, ph));
                    },
                    Qt::QueuedConnection);
            });
        return;
    }

    if (item.source == QLatin1String("extension")) {
        const QString key = item.key;
        const QString corePaletteHex = item.corePaletteHex;
        const QString corePlaceholderHex = item.corePlaceholderHex;
        IpcServer::Reply syncReply = [guard, flight, key, corePaletteHex, corePlaceholderHex](const QJsonObject &payload) {
            if (!guard || guard->m_shuttingDown || !flight->wanted) return;
            const QString status = payload.value(QStringLiteral("status")).toString(QStringLiteral("transient_missing"));
            const QString path = payload.value(QStringLiteral("path")).toString();
            const QString contentId = payload.value(QStringLiteral("content_id")).toString();
            const int tier = static_cast<int>(payload.value(QStringLiteral("tier")).toInteger(0));
            const bool opaque = payload.value(QStringLiteral("opaque")).toBool(true);
            std::optional<std::uint32_t> avgRgb;
            if (payload.contains(QStringLiteral("avg_rgb")) && payload.value(QStringLiteral("avg_rgb")).isDouble()) {
                const qint64 rawRgb = payload.value(QStringLiteral("avg_rgb")).toInteger(-1);
                if (rawRgb >= 0 && rawRgb <= 0xFFFFFFLL) {
                    avgRgb = static_cast<std::uint32_t>(rawRgb);
                }
            }
            const QString pal = payload.value(QStringLiteral("palette")).toString(corePaletteHex);
            const QString ph = payload.value(QStringLiteral("placeholder")).toString(corePlaceholderHex);
            guard->onArtworkSyncJobCompleted(
                flight,
                buildArtworkSyncResultObject(key, status, path, contentId, tier, opaque, avgRgb, pal, ph));
        };
        PendingExtensionArtworkRequest req{
            item.extensionId, item.connectionId, item.artworkRef, item.sha256,
            item.routeId, item.artworkHandle, item.catalogueSerial, item.catalogueDetail,
            item.tier, item.allowNowPlaying1024, item.priority, item.negativeCacheKey,
            QStringLiteral("path"), item.forceCheck, item.isCurrentTrack, item.currentTrackIdentity,
            std::move(syncReply), clientId, key,
            item.recordingId, item.releaseId, item.listingId, item.corePaletteHex, item.corePlaceholderHex,
            item.subjectUri, item.mediaItem, item.subjectConnectionId, item.subjectProvisional,
        };
        req.isAccountAvatar = item.isAccountAvatar;
        req.flight = flight;
        req.version = item.version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = item.transport;
        req.requestedRef = item.artworkRef;
        req.requestedProvisional = item.subjectProvisional;
        if (!m_shuttingDown && m_core.m_extensions != nullptr
            && !req.routeId.isEmpty() && !req.artworkHandle.isEmpty()
            && req.catalogueSerial > 0
            && m_catalogueRoutes.contains(req.routeId)
            && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
            resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        } else {
            flight->extTrackRequestId = resolveExtensionArtworkViaHelper(std::move(req));
        }
    }
}

void RuntimeIpcV2::pumpArtworkSyncAdmissions()
{
    if (m_shuttingDown || m_pumpingArtwork) return;
    m_pumpingArtwork = true;
    using muzaiten::artwork::Priority;
    struct Candidate {
        quint64 client;
        DesiredArtworkEntry *entry;
        int round;
        quint64 lastTurn;
    };
    const auto now = artworkSyncNowMs();
    const bool allowPrefetch = !hasPendingOrActiveHighPriorityArtworkSync();
    qint64 delay = 0;
    QVector<Candidate> candidates;
    QVector<DesiredArtworkEntry *> active;
    QSet<ArtworkFlight *> seen;
    int local = 0;
    int extension = 0;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        int rounds[3]{};
        for (const auto &key : std::as_const(client->rank)) {
            auto it = client->desired.find(key);
            if (it == client->desired.end() || it->item.resident || it->completed) continue;
            const auto &item = it->item;
            const bool ext = item.source == QLatin1String("extension");
            if (it->flight) {
                if (!seen.contains(it->flight.get())) {
                    seen.insert(it->flight.get());
                    active.append(&it.value());
                    ++(ext ? extension : local);
                }
                continue;
            }
            qint64 remaining = 0;
            if (item.priority == Priority::Prefetch) {
                if (!allowPrefetch) continue;
                remaining = kArtworkPrefetchIdleMs - client->reportedIdleMs - (now - client->lastSyncAtMs);
            } else if (item.priority == Priority::Viewport && client->reportedIdleMs < kArtworkDwellIdleOverrideMs) {
                remaining = (ext ? kArtworkDwellExtensionMs : kArtworkDwellLocalMs) - (now - it->firstSeenMs);
            }
            if (remaining > 0) {
                if (!delay || delay > remaining) delay = remaining;
                continue;
            }
            candidates.append({client.key(), &it.value(), rounds[static_cast<int>(item.priority)]++, client->lastTurn});
        }
    }
    // Serve one row per client per round. Rotate ties toward the least recently served client.
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        return std::tie(a.entry->item.priority, a.round, a.lastTurn, a.client)
             < std::tie(b.entry->item.priority, b.round, b.lastTurn, b.client);
    });
    for (const auto &candidate : candidates) {
        auto &entry = *candidate.entry;
        const auto &item = entry.item;
        if (!artworkConsumerCurrent(candidate.client, item)) {
            entry.completed = true;
            enqueueArtworkReadyItem(candidate.client, buildArtworkSyncResultObject(
                item.key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt));
            continue;
        }
        const auto duplicate = std::ranges::find_if(active, [&](const auto *other) {
            return other->flight && other->sameDemand(item);
        });
        if (duplicate != active.end()) {
            entry.admitted = true;
            entry.flight = (*duplicate)->flight;
            if (m_telemetry.enabled()) {
                entry.admissionUs = m_telemetry.monotonicUs();
                if ((*duplicate)->dispatchUs) entry.dispatchUs = entry.admissionUs;
            }
            continue;
        }
        const bool ext = item.source == QLatin1String("extension");
        const bool bulk = item.priority == Priority::Prefetch
            || (item.routeId.isNull() && item.priority != Priority::Critical);
        const int limit = ext ? ExtensionArtwork::maxPending - (bulk ? ExtensionArtwork::reservedPrioritySlots : 0)
                              : kLocalArtworkLimit;
        auto &count = ext ? extension : local;
        if (count >= limit) continue;
        m_artworkSyncClients[candidate.client].lastTurn = ++m_artworkTurn;
        admitArtworkSyncEntry(candidate.client, entry);
        if (entry.flight) {
            ++count;
            active.append(&entry);
        }
    }
    if (!allowPrefetch && !hasPendingOrActiveHighPriorityArtworkSync()) delay = 1;
    m_pumpingArtwork = false;
    syncArtworkSyncDwellTimer(delay);
}

void RuntimeIpcV2::cleanupClientArtworkSync(quint64 clientId)
{
    if (clientId == 0) return;
    auto it = m_artworkSyncClients.find(clientId);
    if (it == m_artworkSyncClients.end()) return;

    QVector<Flight> droppedJobs;
    for (const auto &entry : std::as_const(it->desired)) {
        if (entry.flight) droppedJobs.append(entry.flight);
    }
    m_artworkSyncClients.erase(it);

    reconcileAllArtworkSyncQueues(droppedJobs);
    pumpArtworkSyncAdmissions();

    if (m_artworkReadyCoalesceTimer != nullptr && m_artworkReadyCoalesceTimer->isActive()) {
        bool anyQueued = false;
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            if (!cit->readyQueue.isEmpty()) {
                anyQueued = true;
                break;
            }
        }
        if (!anyQueued) {
            m_artworkReadyCoalesceTimer->stop();
        }
    }
}

QJsonObject RuntimeIpcV2::handleArtworkSync(const QJsonObject &args)
{
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError(QStringLiteral("artwork-sync requires a connected IPC client"),
                         QStringLiteral("unavailable"));
    }
    if (args.contains(QStringLiteral("items")) && !args.value(QStringLiteral("items")).isArray()) {
        return makeError(QStringLiteral("artwork-sync \"items\" must be an array"),
                         QStringLiteral("invalid-request"));
    }

    const qint64 nowMs = artworkSyncNowMs();
    const qint64 idleMs = std::clamp<qint64>(args.value(QStringLiteral("idle_ms")).toInteger(0),
                                              0, kArtworkPrefetchIdleMs);
    const QJsonArray itemsArr = args.value(QStringLiteral("items")).toArray();
    const qsizetype itemCount = std::min(itemsArr.size(), kArtworkSyncMaxItems);

    auto &client = m_artworkSyncClients[clientId];
    client.clientId = clientId;
    client.lastSyncAtMs = nowMs;
    client.reportedIdleMs = idleMs;

    auto *store = ensureArtworkStore();
    if (m_artworkVersions.size() >= 256) {
        m_artworkVersions.removeIf([](auto it) { return it.value().expired(); });
    }
    QHash<QString, DesiredArtworkEntry> oldDesired = std::move(client.desired);
    QHash<QString, DesiredArtworkEntry> newDesired;
    newDesired.reserve(static_cast<int>(itemCount));

    QJsonArray syncResults;
    std::vector<std::pair<std::string, int>> localTouches;
    std::vector<std::pair<std::string, int>> extTouches;
    QVector<Flight> droppedJobs;
    const auto demandUs = m_telemetry.enabled() ? m_telemetry.monotonicUs() : 0;
    client.rank.clear();
    client.readyQueue.clear();
    auto getCoreReader = [&]() -> muzaiten::domain::CoreStore * {
        return ensureArtworkSyncCoreReader();
    };

    struct ParsedSyncEntry {
        ArtworkSyncItem item;
        bool isCoreKey = false;
        bool invalidCurrent = false;
        bool staleCatalogueHandle = false;
        bool subjectConnectionKnown = false;
    };
    QVector<ParsedSyncEntry> mergedEntries;
    mergedEntries.reserve(static_cast<int>(itemCount));
    QHash<QString, qsizetype> mergedIndexByKey;
    mergedIndexByKey.reserve(static_cast<int>(itemCount));

    for (qsizetype i = 0; i < itemCount; ++i) {
        if (!itemsArr.at(i).isObject()) continue;
        const QJsonObject obj = itemsArr.at(i).toObject();
        const QString key = obj.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) continue;

        ParsedSyncEntry parsed;
        ArtworkSyncItem &item = parsed.item;
        item.key = key;
        item.generation = obj.value(QStringLiteral("generation")).toInteger(-1);
        item.source = obj.value(QStringLiteral("source")).toString().trimmed().toLower();
        item.resident = obj.value(QStringLiteral("resident")).toBool(false);
        item.forceCheck = obj.value(QStringLiteral("force_check")).toBool(false);
        item.contentId = obj.value(QStringLiteral("content_id")).toString().trimmed().toLower();
        item.filePath = obj.value(QStringLiteral("file_path")).toString();
        if (item.filePath.isEmpty()) item.filePath = obj.value(QStringLiteral("path")).toString();
        item.directory = obj.value(QStringLiteral("directory")).toString();
        item.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
        if (item.mediaUri.isEmpty()) {
            if (key.startsWith(QLatin1String("muzaiten-ext:"))) item.mediaUri = key;
            else if (item.filePath.startsWith(QLatin1String("muzaiten-ext:"))) item.mediaUri = item.filePath;
        }
        item.extensionId = obj.value(QStringLiteral("extension_id")).toString();
        item.connectionId = obj.value(QStringLiteral("connection_id")).toString();
        item.artworkRef = obj.value(QStringLiteral("artwork_ref")).toString();
        item.isAccountAvatar = obj.value(QStringLiteral("account_avatar")).toBool(false);
        item.subjectProvisional = obj.value(QStringLiteral("provisional")).toBool()
            || obj.value(QStringLiteral("ext_artwork_provisional")).toBool();
        item.sha256 = obj.value(QStringLiteral("artwork_sha256")).toString();
        if (item.sha256.isEmpty()) item.sha256 = obj.value(QStringLiteral("sha256")).toString();
        item.recordingId = obj.value(QStringLiteral("recording_id")).toString().trimmed();
        item.releaseId = obj.value(QStringLiteral("release_id")).toString().trimmed();
        item.listingId = obj.value(QStringLiteral("listing_id")).toString().trimmed();
        item.preferRelease = obj.value(QStringLiteral("prefer_release")).toBool(true);

        parsed.isCoreKey = key.startsWith(QLatin1String("core:"));
        if (parsed.isCoreKey) {
            const QString coreId = key.mid(5).trimmed();
            if (item.recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) {
                item.recordingId = coreId;
            }
            if (item.releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) {
                item.releaseId = coreId;
            }
        }

        const QString routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            obj.value(QStringLiteral("route_id")).toString());
        const QString artworkHandle = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            obj.value(QStringLiteral("artwork_handle")).toString());

        if (item.source == QLatin1String("current")) {
            item.isCurrentTrack = true;
            const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
            if (cur.path.isEmpty()) {
                parsed.invalidCurrent = true;
            } else {
                item.currentTrackIdentity = artworkKeyForTrack(cur);
                if (cur.localCatalogue) {
                    if (item.recordingId.isEmpty()) {
                        item.recordingId = !cur.localCatalogue->canonicalRecording.isEmpty()
                            ? cur.localCatalogue->canonicalRecording
                            : cur.localCatalogue->recording;
                    }
                    if (item.releaseId.isEmpty()) item.releaseId = cur.localCatalogue->release;
                }
                if (item.listingId.isEmpty()) item.listingId = cur.extensionListingId;
                if (cur.hasServiceSource()) {
                    item.source = QStringLiteral("extension");
                    if (item.mediaUri.isEmpty()) item.mediaUri = cur.path;
                    if (const auto media = MediaRef::fromUri(cur.path)) {
                        item.extensionId = media->extensionId;
                        item.subjectUri = media->toUri();
                        item.mediaItem = media->item;
                    } else if (cur.extensionListing) {
                        item.extensionId = cur.extensionListing->ownerExtension;
                    }
                    item.connectionId = cur.extensionConnectionId;
                    item.artworkRef = cur.extensionArtworkRef;
                    item.sha256 = cur.extensionArtworkSha256;
                    item.subjectProvisional = cur.extensionArtworkProvisional;
                    item.subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                        ? QString{}
                        : cur.extensionConnectionId;
                    parsed.subjectConnectionKnown = true;
                } else {
                    item.source = QStringLiteral("local");
                    item.filePath = cur.path;
                    item.directory = !cur.parentDir.isEmpty() ? cur.parentDir : QFileInfo(cur.path).absolutePath();
                }
            }
        } else if (item.source.isEmpty()) {
            if (parsed.isCoreKey) {
                item.source = QStringLiteral("core");
            } else {
                item.source = (!item.extensionId.isEmpty() || !item.artworkRef.isEmpty()
                               || !artworkHandle.isEmpty() || isExtensionMedia(item.mediaUri))
                    ? QStringLiteral("extension")
                    : QStringLiteral("local");
            }
        }

        item.priority = parseArtworkPriority(obj, item.isCurrentTrack);
        const int requestedPx = obj.contains(QStringLiteral("tier"))
            ? parseClampedInt(obj, QStringLiteral("tier"), 256, 16, ArtworkSizing::kMaxCoverSize)
            : parseClampedInt(obj, QStringLiteral("size"), 256, 16, ArtworkSizing::kMaxCoverSize);
        item.allowNowPlaying1024 = item.isCurrentTrack
            || item.priority == muzaiten::artwork::Priority::Critical
            || obj.value(QStringLiteral("now_playing")).toBool(false);
        item.tier = ArtworkSizing::canonicalTier(requestedPx, item.allowNowPlaying1024);

        if (item.source == QLatin1String("local")) {
            if (!item.directory.isEmpty() && item.filePath == item.directory) {
                item.filePath.clear();
            } else if (item.directory.isEmpty() && !item.filePath.isEmpty()) {
                const QFileInfo fi(item.filePath);
                if (fi.isDir()) {
                    item.directory = item.filePath;
                    item.filePath.clear();
                } else {
                    item.directory = fi.absolutePath();
                }
            }
        }

        // Resolve catalogue handle metadata when provided for extension items.
        if (item.source == QLatin1String("extension") && !artworkHandle.isEmpty()) {
            const auto route = m_catalogueRoutes.constFind(routeId);
            const bool hasExplicitDetail = obj.contains(QStringLiteral("detail"));
            const bool explicitDetail = obj.value(QStringLiteral("detail")).toBool(false);
            const quint64 explicitSerial = obj.contains(QStringLiteral("serial"))
                ? static_cast<quint64>(std::max<qint64>(0, obj.value(QStringLiteral("serial")).toInteger(0)))
                : 0;
            if (route == m_catalogueRoutes.cend() || !route->lastSession || route->clientId != clientId) {
                parsed.staleCatalogueHandle = true;
            } else {
                const auto *found = (hasExplicitDetail && !explicitDetail) ? nullptr : route->artwork(artworkHandle, true);
                const bool matchedDetail = (found != nullptr);
                if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->artwork(artworkHandle, false);
                const quint64 matchedSerial = matchedDetail ? route->lastDetailSerial : route->lastPageSerial;
                if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) {
                    parsed.staleCatalogueHandle = true;
                } else {
                    item.routeId = routeId;
                    item.artworkHandle = artworkHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.extensionId = route->extensionId;
                    item.connectionId = route->lastSession->connection.id;
                    item.artworkRef = found->ref;
                    item.sha256 = found->sha256 ? QString::fromLatin1(found->sha256->toHex()) : QString{};
                    const auto meta = route->artworkMeta(artworkHandle, matchedDetail);
                    item.subjectUri = meta.subjectUri;
                    item.mediaItem = meta.mediaItem;
                    item.subjectConnectionId = meta.subjectConnectionId;
                    item.subjectProvisional = meta.subjectProvisional;
                    parsed.subjectConnectionKnown = true;
                }
            }
        }

        if (item.subjectUri.isEmpty() && !item.mediaUri.isEmpty()) {
            if (const auto media = MediaRef::fromUri(item.mediaUri)) {
                if (item.extensionId.isEmpty()) item.extensionId = media->extensionId;
                item.subjectUri = media->toUri();
                item.mediaItem = media->item;
            }
        }
        if (!parsed.subjectConnectionKnown) {
            item.subjectConnectionId = item.connectionId;
        }

        if (const auto existingIt = mergedIndexByKey.constFind(key); existingIt != mergedIndexByKey.cend()) {
            auto &existing = mergedEntries[existingIt.value()];
            if (item.generation != existing.item.generation
                || (item.source == QLatin1String("extension") && existing.item.source == item.source
                    && (item.extensionId != existing.item.extensionId || item.connectionId != existing.item.connectionId
                        || item.isAccountAvatar != existing.item.isAccountAvatar
                        || item.subjectUri != existing.item.subjectUri
                        || item.subjectConnectionId != existing.item.subjectConnectionId
                        || item.artworkRef != existing.item.artworkRef || item.sha256 != existing.item.sha256))) {
                if (item.generation >= existing.item.generation) existing = std::move(parsed);
                continue;
            }
            existing.item.tier = std::max(existing.item.tier, item.tier);
            existing.item.allowNowPlaying1024 = existing.item.allowNowPlaying1024 || item.allowNowPlaying1024;
            if (static_cast<std::uint8_t>(item.priority) < static_cast<std::uint8_t>(existing.item.priority)) {
                existing.item.priority = item.priority;
            }
            existing.item.isCurrentTrack = existing.item.isCurrentTrack || item.isCurrentTrack;
            if (existing.item.currentTrackIdentity.isEmpty() && !item.currentTrackIdentity.isEmpty()) {
                existing.item.currentTrackIdentity = item.currentTrackIdentity;
            }
            existing.item.forceCheck = existing.item.forceCheck || item.forceCheck;
            existing.item.resident = existing.item.resident && item.resident;
            if (existing.item.recordingId.isEmpty() && !item.recordingId.isEmpty()) {
                existing.item.recordingId = item.recordingId;
            }
            if (existing.item.releaseId.isEmpty() && !item.releaseId.isEmpty()) {
                existing.item.releaseId = item.releaseId;
            }
            if (existing.item.listingId.isEmpty() && !item.listingId.isEmpty()) {
                existing.item.listingId = item.listingId;
            }
            if (existing.item.filePath.isEmpty() && !item.filePath.isEmpty()) {
                existing.item.filePath = item.filePath;
            }
            if (existing.item.directory.isEmpty() && !item.directory.isEmpty()) {
                existing.item.directory = item.directory;
            }
            if (existing.item.mediaUri.isEmpty() && !item.mediaUri.isEmpty()) {
                existing.item.mediaUri = item.mediaUri;
            }
            if (existing.item.contentId.isEmpty() && !item.contentId.isEmpty()) {
                existing.item.contentId = item.contentId;
            }
            if (existing.item.extensionId.isEmpty() && !item.extensionId.isEmpty()) {
                existing.item.extensionId = item.extensionId;
            }
            if (existing.item.connectionId.isEmpty() && !item.connectionId.isEmpty()) {
                existing.item.connectionId = item.connectionId;
            }
            if (existing.item.artworkRef.isEmpty() && !item.artworkRef.isEmpty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = item.subjectProvisional;
            } else if (existing.item.subjectProvisional && !item.subjectProvisional && !item.artworkRef.isEmpty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = false;
            }
            if (existing.item.sha256.isEmpty() && !item.sha256.isEmpty()) {
                existing.item.sha256 = item.sha256;
            }
            if (existing.item.subjectUri.isEmpty() && !item.subjectUri.isEmpty()) {
                existing.item.subjectUri = item.subjectUri;
            }
            if (existing.item.mediaItem.isEmpty() && !item.mediaItem.isEmpty()) {
                existing.item.mediaItem = item.mediaItem;
            }
            if (!existing.subjectConnectionKnown && parsed.subjectConnectionKnown) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
                existing.subjectConnectionKnown = true;
            } else if (existing.item.subjectConnectionId.isEmpty() && !existing.subjectConnectionKnown
                       && !item.subjectConnectionId.isEmpty()) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
            }
            if (existing.item.artworkHandle.isNull() && !item.artworkHandle.isNull()) {
                existing.item.routeId = item.routeId;
                existing.item.artworkHandle = item.artworkHandle;
                existing.item.catalogueSerial = item.catalogueSerial;
                existing.item.catalogueDetail = item.catalogueDetail;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            if ((existing.item.source == QLatin1String("core") || existing.invalidCurrent)
                && !parsed.invalidCurrent
                && (item.source == QLatin1String("local") || item.source == QLatin1String("extension"))) {
                existing.item.source = item.source;
                existing.invalidCurrent = false;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            continue;
        }

        mergedIndexByKey.insert(key, mergedEntries.size());
        mergedEntries.push_back(std::move(parsed));
    }

    for (ParsedSyncEntry &parsed : mergedEntries) {
        ArtworkSyncItem item = std::move(parsed.item);
        const QString key = item.key;
        client.rank.append(key);
        const bool isCoreKey = parsed.isCoreKey;
        const bool invalidCurrent = parsed.invalidCurrent;
        const bool staleCatalogueHandle = parsed.staleCatalogueHandle;

        // Preserve firstSeenMs from previous desired entry so smooth scrolling never resets dwell.
        const auto prevIt = oldDesired.find(key);
        const bool hadPrev = (prevIt != oldDesired.end());
        const qint64 firstSeenMs = hadPrev ? prevIt->firstSeenMs : nowMs;

        // Fill missing extension artworkRef from AppCore's extension metadata cache (respecting public->any pin rule)
        // before computing dedup keys or falling back to Core.
        if (item.artworkRef.isEmpty() && !item.mediaUri.isEmpty()
            && (item.source == QLatin1String("extension")
                || (item.source == QLatin1String("local")
                    && item.mediaUri.startsWith(QLatin1String("muzaiten-ext:"))))) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    item.mediaUri, item.connectionId, &item.metaCacheBlockedByPin)) {
                item.source = QStringLiteral("extension");
                if (item.extensionId.isEmpty()) item.extensionId = hint->extensionId;
                item.artworkRef = hint->artworkRef;
                item.subjectProvisional = hint->provisional;
                item.subjectConnectionId = hint->isPublic
                    ? QString{}
                    : (!hint->connectionId.isEmpty() ? hint->connectionId : item.connectionId);
                parsed.subjectConnectionKnown = true;
                if (item.sha256.isEmpty() && !hint->artworkSha256.isEmpty()) item.sha256 = hint->artworkSha256;
                if (item.listingId.isEmpty() && !hint->listingId.isEmpty()) item.listingId = hint->listingId;
                if (item.recordingId.isEmpty() && !hint->recordingId.isEmpty()) item.recordingId = hint->recordingId;
                if (item.releaseId.isEmpty() && !hint->releaseId.isEmpty()) item.releaseId = hint->releaseId;
                item.metaCacheFilled = true;
            }
        }
        if (item.source == QLatin1String("local") && item.directory.isEmpty() && item.filePath.isEmpty()
            && !item.subjectUri.isEmpty() && !item.extensionId.isEmpty()) {
            item.source = QStringLiteral("extension");
        }

        if (item.source == QLatin1String("extension") && !staleCatalogueHandle && !item.resident) {
            item.transport = artworkTransport(item.extensionId);
            const bool refresh = item.forceCheck && (!hadPrev || !prevIt->item.forceCheck
                || item.generation < 0 || item.generation != prevIt->item.generation);
            // Umber may change both the request key and generation on a
            // timed retry. Supersession belongs to the scoped subject.
            const auto live = item.subjectUri.isEmpty() ? Version{} :
                m_artworkVersions.value({item.extensionId, item.subjectConnectionId, item.subjectUri, QString{}}).lock();
            if (live && live->withdrawn && live->withdrawn->ref == item.artworkRef
                && live->withdrawn->sha == item.sha256 && live->withdrawn->provisional == item.subjectProvisional) {
                // A withdrawn descriptor cannot revoke the newer image. Use
                // the current scoped subject, or pause while it is in flight.
                const auto hit = store->probeExtensionSubject(item.extensionId.toStdString(),
                    item.subjectConnectionId.toStdString(), item.subjectUri.toStdString(),
                    item.tier, item.allowNowPlaying1024);
                auto result = live->publishedTier && hit.hit && !hit.provisional
                    ? buildArtworkSyncResultObject(key, QStringLiteral("ready"),
                        QFile::decodeName(QByteArray::fromStdString(hit.path)),
                        QString::fromStdString(hit.contentId), hit.tier, hit.opaque, hit.avgRgb)
                    : buildArtworkSyncResultObject(key, QStringLiteral("transient_missing"),
                        {}, {}, 0, true, std::nullopt);
                if (item.generation >= 0) result.insert(QStringLiteral("generation"), item.generation);
                syncResults.append(result);
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
            item.version = artworkVersion(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                          item.artworkRef, item.sha256, item.subjectProvisional, refresh);
        }

        const auto emitSyncTelemetry = [&](const QString &verdict, const QString &reasonCode,
                                           int deliveredTier = 0, bool viaCore = false) {
            if (!m_telemetry.enabled()) return;
            muzaiten::runtime::ArtworkTelemetryEvent ev;
            ev.event = QStringLiteral("sync_item");
            ev.subjectKey = key;
            ev.verdict = verdict;
            ev.reasonCode = reasonCode;
            ev.source = item.source;
            ev.extensionId = item.extensionId;
            ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
            ev.tier = item.tier;
            ev.deliveredTier = deliveredTier;
            ev.forceCheck = item.forceCheck;
            ev.metaCacheHit = item.metaCacheFilled;
            ev.metaCacheBlockedByPin = item.metaCacheBlockedByPin;
            ev.coreFallback = viaCore;
            ev.clientId = static_cast<qint64>(clientId);
            m_telemetry.emitEvent(std::move(ev));
        };

        if (item.source == QLatin1String("local")) {
            // Keep recent misses eligible for a file-created notification even
            // after the client has withdrawn them from active demand.
            if (client.localDirectories.size() >= 2 * kArtworkSyncMaxItems
                && !client.localDirectories.contains(key))
                client.localDirectories.clear();
            client.localDirectories.insert(key, QFile::encodeName(item.directory));
            item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                QFile::encodeName(item.directory).toStdString(),
                QFile::encodeName(item.filePath).toStdString(),
                item.tier);
        } else if (item.source == QLatin1String("extension")) {
            const QString effectiveDedupRef = !item.artworkRef.isEmpty()
                ? item.artworkRef
                : (!item.mediaItem.isEmpty() ? (QStringLiteral("item:") + item.mediaItem) : QString{});
            item.negativeCacheKey = extensionArtworkNegativeKey(
                item.extensionId, item.connectionId, effectiveDedupRef, item.sha256, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                item.extensionId.toUtf8().toStdString(),
                item.connectionId.toUtf8().toStdString(),
                effectiveDedupRef.toUtf8().toStdString(),
                item.sha256.toUtf8().toStdString(),
                item.tier);
        }

        // Resident items need no display delivery. Evidence can still be incomplete.
        if (item.resident) {
            if (isValidSha256HexString(item.contentId)) {
                if (item.source == QLatin1String("extension")) {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, item.contentId.toStdString());
                    extTouches.emplace_back(item.contentId.toStdString(), item.tier);
                } else {
                    if (item.source == QLatin1String("local") && !item.isCoreFallbackLocal)
                        reconcileLocalArtwork(item.directory, item.filePath, item.contentId.toStdString(), item.tier);
                    localTouches.emplace_back(item.contentId.toStdString(), item.tier);
                }
            } else if (item.source == QLatin1String("local") && (!item.directory.isEmpty() || !item.filePath.isEmpty())) {
                const auto probe = store->probeLocal(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                    localTouches.emplace_back(probe.contentId, probe.tier);
                }
            } else if (item.source == QLatin1String("extension") && !item.extensionId.isEmpty()) {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto probe = store->selectExtension(request, item.tier, item.allowNowPlaying1024).probe;
                if (probe.hit) {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                    extTouches.emplace_back(probe.contentId, probe.tier);
                }
            }
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.admitted = false;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
            continue;
        }

        if (invalidCurrent) {
            syncResults.append(buildArtworkSyncResultObject(
                key, QStringLiteral("definitive_missing"), {}, {}, 0, true, std::nullopt));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
            continue;
        }

        auto emitWarmReady = [&](const muzaiten::artwork::ProbeResult &probe, bool isExtTouch,
                                 const QString &pal, const QString &ph,
                                 const QString &reasonCode, bool viaCore = false) {
            if (!viaCore && isExtTouch) {
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                if (!probe.provisional) recoverArtworkOriginal(item, probe);
            } else if (!viaCore && !item.isCoreFallbackLocal)
                reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
            emitSyncTelemetry(QStringLiteral("ready"), reasonCode, probe.tier, viaCore);
            const QString path = QFile::decodeName(QByteArray::fromStdString(probe.path));
            const QString contentId = QString::fromStdString(probe.contentId);
            if (isExtTouch) {
                extTouches.emplace_back(probe.contentId, probe.tier);
            } else {
                localTouches.emplace_back(probe.contentId, probe.tier);
            }
            if (item.isCurrentTrack && m_core.m_player
                && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                m_currentArtworkKey = contentId + QLatin1Char('-') + QString::number(probe.tier);
                m_currentArtworkPath = path;
            }
            syncResults.append(buildArtworkSyncResultObject(
                key, QStringLiteral("ready"), path, contentId, probe.tier, probe.opaque, probe.avgRgb, pal, ph));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert(key, std::move(entry));
        };

        auto tryCoreFallback = [&](CoreArtworkLookup &lookupOut, bool allowLowerTierFallback) -> bool {
            if (item.recordingId.isEmpty() && item.releaseId.isEmpty()) {
                return false;
            }
            auto *core = getCoreReader();
            if (core == nullptr) return false;
            lookupOut = resolveArtworkViaCore(
                core, item.recordingId, item.releaseId, item.preferRelease, item.tier,
                item.allowNowPlaying1024, /*hintsOnly=*/false, allowLowerTierFallback);
            item.corePaletteHex = lookupOut.paletteHex;
            item.corePlaceholderHex = lookupOut.placeholderHex;
            if (!lookupOut.contentId.isEmpty()) item.coreContentId = lookupOut.contentId;
            if (lookupOut.warmHit.hit) {
                const QString coreReason = (lookupOut.warmHit.tier >= item.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
                emitWarmReady(lookupOut.warmHit, lookupOut.warmHitIsExtension,
                              lookupOut.paletteHex, lookupOut.placeholderHex,
                              coreReason, /*viaCore=*/true);
                return true;
            }
            return false;
        };

        // Non-resident items:
        // 1. Direct alias warm hit in ArtworkStore (local file's own art ALWAYS wins over Core).
        // 2. Core cross-service resolution (direct depicted-by -> localFilePaths -> 1-hop similar-cover).
        // 3. Dwell-gated cold work (returning immediate "pending" with palette/placeholder if Core knew them).
        if (item.source == QLatin1String("core")
            || (item.source == QLatin1String("local") && item.directory.isEmpty() && item.filePath.isEmpty())) {
            CoreArtworkLookup coreLookup;
            if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                continue;
            }
            if (!coreLookup.fallbackLocalPath.isEmpty()) {
                item.source = QStringLiteral("local");
                item.filePath = coreLookup.fallbackLocalPath;
                item.directory = QFileInfo(item.filePath).absolutePath();
                item.isCoreFallbackLocal = true;
                item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier);
                if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            } else {
                const bool isExtensionKey = key.startsWith(QLatin1String("muzaiten-ext:"));
                const QString missStatus = isExtensionKey
                    ? QStringLiteral("transient_missing")
                    : (isCoreKey || item.source == QLatin1String("core")
                        ? QStringLiteral("missing")
                        : QStringLiteral("definitive_missing"));
                const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                emitSyncTelemetry(
                    hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                    item.metaCacheBlockedByPin
                        ? QStringLiteral("miss_meta_cache_pin_mismatch")
                        : (isExtensionKey
                            ? QStringLiteral("miss_empty_ext_ref_and_no_cache")
                            : QStringLiteral("miss_local_file_missing")),
                    0, /*viaCore=*/true);
                syncResults.append(buildArtworkSyncResultObject(
                    key, missStatus, {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
        } else if (item.source == QLatin1String("local")) {
            if (item.forceCheck) {
                m_localArtworkMisses.remove(item.negativeCacheKey);
            } else {
                // 1. Direct alias hit in ArtworkStore (local file's own art ALWAYS wins over Core).
                const auto probe = store->probeLocal(
                    QFile::encodeName(item.directory).toStdString(),
                    QFile::encodeName(item.filePath).toStdString(),
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    m_localArtworkMisses.remove(item.negativeCacheKey);
                    emitWarmReady(probe, /*isExtTouch=*/false, {}, {}, QStringLiteral("ready_local_probe"));
                    continue;
                }
                if (localArtworkMissCurrent(item.negativeCacheKey, item.directory, item.filePath)) {
                    // Local file was already confirmed missing: Core fallback may now supply art.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    bool switchedToFallbackLocal = false;
                    if (!coreLookup.fallbackLocalPath.isEmpty()
                        && coreLookup.fallbackLocalPath != item.filePath) {
                        const QString fbDir = QFileInfo(coreLookup.fallbackLocalPath).absolutePath();
                        const QString fbNegKey = localArtworkNegativeKey(
                            fbDir, coreLookup.fallbackLocalPath, item.tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            item.filePath = coreLookup.fallbackLocalPath;
                            item.directory = fbDir;
                            item.isCoreFallbackLocal = true;
                            item.negativeCacheKey = fbNegKey;
                            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                QFile::encodeName(item.directory).toStdString(),
                                QFile::encodeName(item.filePath).toStdString(),
                                item.tier);
                            if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                                syncResults.append(buildArtworkSyncResultObject(
                                    key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                                    item.corePaletteHex, item.corePlaceholderHex));
                            }
                            switchedToFallbackLocal = true;
                        }
                    }
                    if (!switchedToFallbackLocal) {
                        const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                        emitSyncTelemetry(
                            hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                            QStringLiteral("miss_negative_cached"));
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("definitive_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                        DesiredArtworkEntry entry;
                        entry.item = std::move(item);
                        entry.firstSeenMs = firstSeenMs;
                        entry.completed = true;
                        newDesired.insert(key, std::move(entry));
                        continue;
                    }
                } else {
                    // Cold local file: NEVER let warm Core art pre-empt decoding the file's own art.
                    // Fetch Core palette/placeholder hints only for instant pending previews.
                    if (!item.recordingId.isEmpty() || !item.releaseId.isEmpty()) {
                        if (auto *core = getCoreReader()) {
                            const CoreArtworkLookup hints = resolveArtworkViaCore(
                                core, item.recordingId, item.releaseId, item.preferRelease,
                                item.tier, item.allowNowPlaying1024, /*hintsOnly=*/true);
                            item.corePaletteHex = hints.paletteHex;
                            item.corePlaceholderHex = hints.placeholderHex;
                        }
                    }
                    if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty()) {
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("pending"), {}, {}, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                }
            }
        } else if (item.source == QLatin1String("extension")) {
            const bool hasLiveCatalogueHandle = !item.isAccountAvatar && !staleCatalogueHandle
                && m_core.m_extensions != nullptr
                && !item.routeId.isEmpty() && !item.artworkHandle.isEmpty()
                && item.catalogueSerial > 0
                && m_catalogueRoutes.contains(item.routeId)
                && m_core.m_extensions->hasCatalogueRoute(item.routeId);
            // An account-scoped metadata entry blocks reading the private cached
            // artworkRef, not a public mediaItem fetch when connectionId is empty.
            const bool allowMediaItemFetch = !item.isAccountAvatar && !item.mediaItem.isEmpty()
                && (!item.metaCacheBlockedByPin || item.connectionId.isEmpty());
            const bool canFetchByRefOrItem = item.isAccountAvatar
                ? (m_core.m_extensions != nullptr
                   && !item.extensionId.isEmpty()
                   && !item.artworkRef.isEmpty()
                   && m_core.m_extensions->canFetchAccountAvatar(item.extensionId, item.connectionId, item.artworkRef))
                : (!staleCatalogueHandle && m_core.m_extensions != nullptr
                   && !item.extensionId.isEmpty()
                   && (!item.artworkRef.isEmpty() || allowMediaItemFetch)
                   && m_core.m_extensions->canFetchTrackArtwork(item.extensionId, item.connectionId));
            const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;
            if (item.isAccountAvatar && !extFetchable) {
                emitSyncTelemetry(QStringLiteral("fallback"), QStringLiteral("miss_account_avatar_unauthorized"));
                syncResults.append(buildArtworkSyncResultObject(
                    key, QStringLiteral("transient_missing"), {}, {}, 0, true, std::nullopt));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
            if (item.forceCheck) {
                m_extensionArtworkMisses.remove(item.negativeCacheKey);
                if (!extFetchable) {
                    // Cause 4 fix: forceCheck must NEVER disable Core fallback when extension fetch is unavailable.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    if (!coreLookup.fallbackLocalPath.isEmpty()) {
                        item.source = QStringLiteral("local");
                        item.filePath = coreLookup.fallbackLocalPath;
                        item.directory = QFileInfo(item.filePath).absolutePath();
                        item.isCoreFallbackLocal = true;
                        item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                        item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                            QFile::encodeName(item.directory).toStdString(),
                            QFile::encodeName(item.filePath).toStdString(),
                            item.tier);
                        if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                            syncResults.append(buildArtworkSyncResultObject(
                                key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                                item.corePaletteHex, item.corePlaceholderHex));
                        }
                    }
                }
            } else {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
                if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                    store->backfillExtension(request, choice);
                    m_extensionArtworkMisses.remove(item.negativeCacheKey);
                    const auto reason = choice.fromSubject ? QStringLiteral("ready_ext_subject_alias")
                        : item.metaCacheFilled ? QStringLiteral("ready_via_meta_cache_alias")
                                               : QStringLiteral("ready_direct_ext_alias");
                    emitWarmReady(choice.probe, /*isExtTouch=*/true, {}, {}, reason);
                    continue;
                }
                CoreArtworkLookup coreLookup;
                if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/!extFetchable)) {
                    continue;
                }
                if (!extFetchable && !coreLookup.fallbackLocalPath.isEmpty()) {
                    item.source = QStringLiteral("local");
                    item.filePath = coreLookup.fallbackLocalPath;
                    item.directory = QFileInfo(item.filePath).absolutePath();
                    item.isCoreFallbackLocal = true;
                    item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                    item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                        QFile::encodeName(item.directory).toStdString(),
                        QFile::encodeName(item.filePath).toStdString(),
                        item.tier);
                    if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                        syncResults.append(buildArtworkSyncResultObject(
                            key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                } else if (!extFetchable) {
                    const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                    const QString missReason = (m_core.m_extensions == nullptr)
                        ? QStringLiteral("miss_helper_unavailable")
                        : (item.metaCacheBlockedByPin
                            ? QStringLiteral("miss_meta_cache_pin_mismatch")
                            : QStringLiteral("miss_empty_ext_ref_and_no_cache"));
                    emitSyncTelemetry(
                        hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                        missReason);
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("transient_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert(key, std::move(entry));
                    continue;
                } else if (m_extensionArtworkMisses.contains(item.negativeCacheKey)) {
                    const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                    emitSyncTelemetry(
                        hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                        QStringLiteral("miss_negative_cached"));
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("definitive_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert(key, std::move(entry));
                    continue;
                } else if (!item.corePaletteHex.isEmpty() || !item.corePlaceholderHex.isEmpty() || !item.coreContentId.isEmpty()) {
                    syncResults.append(buildArtworkSyncResultObject(
                        key, QStringLiteral("pending"), {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            }
            if (item.source == QLatin1String("extension") && !extFetchable) {
                const bool hasPh = !item.corePlaceholderHex.isEmpty() || !item.corePaletteHex.isEmpty();
                const QString missReason = (m_core.m_extensions == nullptr)
                    ? QStringLiteral("miss_helper_unavailable")
                    : (item.metaCacheBlockedByPin
                        ? QStringLiteral("miss_meta_cache_pin_mismatch")
                        : QStringLiteral("miss_empty_ext_ref_and_no_cache"));
                emitSyncTelemetry(
                    hasPh ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback"),
                    missReason);
                syncResults.append(buildArtworkSyncResultObject(
                    key, QStringLiteral("transient_missing"), {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert(key, std::move(entry));
                continue;
            }
        } else {
            continue;
        }
        emitSyncTelemetry(QStringLiteral("pending"), QStringLiteral("ready_in_flight_pending"));

        DesiredArtworkEntry entry;
        const bool unchanged = hadPrev && !prevIt->completed && prevIt->sameDemand(item)
            && prevIt->item.generation == item.generation
            && prevIt->item.routeId == item.routeId && prevIt->item.artworkHandle == item.artworkHandle
            && (!item.forceCheck || item.generation >= 0);
        if (unchanged) {
            entry = *prevIt;
        } else {
            entry.firstSeenMs = nowMs;
            entry.demandUs = demandUs;
        }
        entry.item = std::move(item);
        newDesired.insert(key, std::move(entry));
    }

    client.desired = std::move(newDesired);
    for (const auto &old : std::as_const(oldDesired)) {
        if (!old.flight) continue;
        droppedJobs.append(old.flight);
        if (!client.desired.contains(old.item.key)) {
            auto result = buildArtworkSyncResultObject(
                old.item.key, QStringLiteral("superseded"), {}, {}, 0, true, std::nullopt);
            if (old.item.generation >= 0) result.insert(QStringLiteral("generation"), old.item.generation);
            enqueueArtworkReadyItem(clientId, std::move(result));
        }
    }
    for (qsizetype i = 0; i < syncResults.size(); ++i) {
        auto result = syncResults.at(i).toObject();
        const auto entry = client.desired.constFind(result.value(QStringLiteral("key")).toString());
        if (entry != client.desired.cend() && entry->item.generation >= 0) {
            result.insert(QStringLiteral("generation"), entry->item.generation);
            syncResults[i] = result;
        }
    }

    // Batched LRU touches in one transaction per source kind.
    std::size_t touched = 0;
    if (!localTouches.empty()) {
        touched += store->touchRenditions(localTouches, /*isExtensionDelivery=*/false);
    }
    if (!extTouches.empty()) {
        touched += store->touchRenditions(extTouches, /*isExtensionDelivery=*/true);
    }

    // Reconcile pending ArtworkStore / Catalogue / ExtensionHost queues against the union of desired keys.
    reconcileAllArtworkSyncQueues(droppedJobs);

    // Immediately admit P0 critical items (and any P1/P2 items whose dwell/idle thresholds are already satisfied).
    pumpArtworkSyncAdmissions();

    int pendingCount = 0;
    for (auto it = client.desired.cbegin(); it != client.desired.cend(); ++it) {
        if (!it->item.resident && !it->completed) ++pendingCount;
    }

    return {
        {QStringLiteral("results"), syncResults},
        {QStringLiteral("pending"), pendingCount},
        {QStringLiteral("touched"), static_cast<qint64>(touched)},
    };
}

muzaiten::domain::CoreStore *RuntimeIpcV2::ensureArtworkSyncCoreReader()
{
    if (m_shuttingDown || !m_core.m_selectedHistory) {
        resetArtworkSyncCoreReader();
        return nullptr;
    }
    scheduleIdleMemoryTrim();
    const auto corePath = m_core.m_selectedHistory->corePath();
    const QString targetFile = corePath.filePath();
    const std::string targetGen = corePath.generationId().text();
    if (!m_artworkSyncCoreReader
        || m_artworkSyncCoreFilePath != targetFile
        || m_artworkSyncCoreGeneration != targetGen) {
        resetArtworkSyncCoreReader();
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(corePath)) {
            m_artworkSyncCoreReader.emplace(std::move(*opened));
            m_artworkSyncCoreFilePath = targetFile;
            m_artworkSyncCoreGeneration = targetGen;
        }
    }
    return m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
}

void RuntimeIpcV2::resetArtworkSyncCoreReader()
{
    m_artworkSyncCoreReader.reset();
    m_artworkSyncCoreFilePath.clear();
    m_artworkSyncCoreGeneration.clear();
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCore(
    muzaiten::domain::CoreStore *coreReader,
    const QString &recordingId,
    const QString &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool hintsOnly,
    bool allowLowerTierFallback)
{
    CoreArtworkLookup out;
    if ((recordingId.isEmpty() && releaseId.isEmpty()) || !m_core.m_selectedHistory) {
        return out;
    }

    muzaiten::domain::CoreStore *core = coreReader ? coreReader : ensureArtworkSyncCoreReader();
    if (core == nullptr) return out;

    const std::string recStd = recordingId.startsWith(QLatin1String("recording_"))
        ? recordingId.toStdString()
        : std::string{};
    std::string relStd = releaseId.startsWith(QLatin1String("release_"))
        ? releaseId.toStdString()
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    // When a caller (e.g. a playlist row or "core:<recording_id>") only knows
    // recording_id, also resolve its owning release_* from Core so release-first
    // depicted-by evidence, palettes, placeholders, and similar-cover links apply.
    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = core->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = core->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.isEmpty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.isEmpty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.isEmpty() && !out.placeholderHex.isEmpty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = QString::fromStdString(art.sha256Hex);
            break;
        }
    }
    if (out.paletteHex.isEmpty() || out.placeholderHex.isEmpty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (hintsOnly) return out;

    auto *store = ensureArtworkStore();

    // 1. Direct depicted-by (already ordered release-first or recording-first by CoreStore).
    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    // 2. Local files linked to this recording via recordingSources().
    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = QString::fromStdString(probe.contentId);
            return out;
        }
        if (out.fallbackLocalPath.isEmpty()) {
            const QString qPath = QFile::decodeName(QByteArray::fromStdString(localPath));
            const QFileInfo fi(qPath);
            if (fi.exists() && fi.isFile() && fi.isReadable()) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    // 3. 1-hop accepted similar-cover neighbors.
    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCoreReadOnly(
    muzaiten::domain::CoreStore *coreReader,
    const muzaiten::artwork::ArtworkStore *store,
    const QString &recordingId,
    const QString &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool allowLowerTierFallback) const
{
    CoreArtworkLookup out;
    if (coreReader == nullptr || (recordingId.isEmpty() && releaseId.isEmpty())) {
        return out;
    }

    const std::string recStd = recordingId.startsWith(QLatin1String("recording_"))
        ? recordingId.toStdString()
        : std::string{};
    std::string relStd = releaseId.startsWith(QLatin1String("release_"))
        ? releaseId.toStdString()
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = coreReader->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = coreReader->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.isEmpty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.isEmpty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.isEmpty() && !out.placeholderHex.isEmpty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = QString::fromStdString(art.sha256Hex);
            break;
        }
    }
    if (out.paletteHex.isEmpty() || out.placeholderHex.isEmpty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (store == nullptr) return out;

    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = QString::fromStdString(probe.contentId);
            return out;
        }
        if (out.fallbackLocalPath.isEmpty()) {
            const QString qPath = QFile::decodeName(QByteArray::fromStdString(localPath));
            const QFileInfo fi(qPath);
            if (fi.exists() && fi.isFile() && fi.isReadable()) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = QString::fromStdString(probe.contentId);
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryStatus()
{
    const auto st = m_telemetry.status();
    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->reporting) ++reportingClients;
    }
    return {
        {QStringLiteral("enabled"), st.enabled},
        {QStringLiteral("session_id"), st.sessionId},
        {QStringLiteral("trace_path"), st.tracePath},
        {QStringLiteral("events_written"), static_cast<qint64>(st.eventsWritten)},
        {QStringLiteral("events_dropped"), static_cast<qint64>(st.eventsDropped)},
        {QStringLiteral("umber_clients_reporting"), reportingClients},
    };
}

QJsonObject RuntimeIpcV2::handleDebugTelemetrySet(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("enabled")) || !args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("debug-telemetry-set requires boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enable = args.value(QStringLiteral("enabled")).toBool();
    const QString pathOverride = args.value(QStringLiteral("path")).toString().trimmed();
    m_telemetry.setEnabled(enable, pathOverride);

    const auto st = m_telemetry.status();
    publishDomainEvent(
        QStringLiteral("telemetry"),
        {QStringLiteral("debug_telemetry")},
        {
            {QStringLiteral("enabled"), st.enabled},
            {QStringLiteral("session_id"), st.sessionId},
            {QStringLiteral("trace_path"), st.tracePath},
        });
    return handleDebugTelemetryStatus();
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryClientState(const QJsonObject &args)
{
    const quint64 clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError(QStringLiteral("debug-telemetry-client-state requires a connected IPC client"),
                         QStringLiteral("unavailable"));
    }
    ClientTelemetryState state;
    state.clientId = clientId;
    state.reporting = args.value(QStringLiteral("reporting")).toBool(true);
    state.view = args.value(QStringLiteral("view")).toString().trimmed();
    state.updatedMs = QDateTime::currentMSecsSinceEpoch();

    const QJsonArray rowsArr = args.value(QStringLiteral("rows")).toArray();
    constexpr qsizetype kMaxClientRows = 256;
    const qsizetype count = std::min(rowsArr.size(), kMaxClientRows);
    state.rows.reserve(static_cast<int>(count));
    for (qsizetype i = 0; i < count; ++i) {
        if (!rowsArr.at(i).isObject()) continue;
        const QJsonObject obj = rowsArr.at(i).toObject();
        ClientTelemetryRowState row;
        row.index = obj.value(QStringLiteral("index")).toInt(-1);
        row.artKey = obj.value(QStringLiteral("art_key")).toString().trimmed();
        if (row.artKey.isEmpty()) row.artKey = obj.value(QStringLiteral("key")).toString().trimmed();
        row.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
        if (row.mediaUri.isEmpty()) row.mediaUri = obj.value(QStringLiteral("path")).toString().trimmed();
        row.clientStatus = obj.value(QStringLiteral("client_status")).toString().trimmed().toLower();
        row.clientFallbackKind = obj.value(QStringLiteral("client_fallback_kind")).toString().trimmed().toLower();
        row.retryFrozen = obj.value(QStringLiteral("retry_frozen")).toBool(
            row.clientFallbackKind == QLatin1String("retry_frozen"));
        row.skippedEmptyRef = obj.value(QStringLiteral("skipped_empty_ref")).toBool(
            row.clientFallbackKind == QLatin1String("skipped_empty_ref"));
        state.rows.push_back(std::move(row));
    }
    const int acceptedRows = static_cast<int>(state.rows.size());
    if (!state.reporting && state.rows.isEmpty()) {
        m_clientTelemetryStates.remove(clientId);
    } else {
        m_clientTelemetryStates.insert(clientId, std::move(state));
    }

    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->reporting) ++reportingClients;
    }
    return {
        {QStringLiteral("session_id"), m_telemetry.sessionId()},
        {QStringLiteral("accepted_rows"), acceptedRows},
        {QStringLiteral("umber_clients_reporting"), reportingClients},
    };
}

QJsonObject RuntimeIpcV2::handleDebugTelemetryExplainArtwork(const QJsonObject &args)
{
    const QString view = args.value(QStringLiteral("view")).toString(QStringLiteral("queue")).trimmed().toLower();
    const bool onlyMissing = args.value(QStringLiteral("only_missing")).toBool(false);
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), 100, 1, 500);
    const int viewDefaultPx = (view == QLatin1String("queue"))
        ? 64
        : (view == QLatin1String("current") ? 512 : 256);
    const int requestedDefaultPx = args.contains(QStringLiteral("tier"))
        ? parseClampedInt(args, QStringLiteral("tier"), viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
        : (args.contains(QStringLiteral("requested_px"))
               ? parseClampedInt(args, QStringLiteral("requested_px"), viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
               : viewDefaultPx);
    const int defaultTier = ArtworkSizing::canonicalTier(
        requestedDefaultPx, /*allowNowPlaying1024=*/view == QLatin1String("current"));

    struct ExplainInput {
        int index = -1;
        bool isCurrent = false;
        QString title;
        QString mediaUri;
        QString subjectUri;
        QString artKey;
        QString source;
        QString filePath;
        QString directory;
        QString extensionId;
        QString connectionId;
        QString subjectConnectionId;
        QString artworkRef;
        QString sha256;
        bool artworkProvisional = false;
        QString listingId;
        QString recordingId;
        QString releaseId;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        bool hasClientState = false;
        QString clientStatus;
        QString clientFallbackKind;
        bool clientRetryFrozen = false;
        bool clientSkippedEmptyRef = false;
    };

    const auto inputFromTrack = [&](const Track &track, int idx, bool isCur) -> ExplainInput {
        ExplainInput in;
        in.index = idx;
        in.isCurrent = isCur;
        in.title = track.title.isEmpty() ? track.filename : track.title;
        in.mediaUri = TrackJson::publicPath(track.path);
        in.artKey = artworkKeyForTrack(track);
        in.listingId = track.extensionListingId;
        if (track.localCatalogue) {
            in.recordingId = !track.localCatalogue->canonicalRecording.isEmpty()
                ? track.localCatalogue->canonicalRecording
                : (!track.localCatalogue->recording.isEmpty()
                       ? track.localCatalogue->recording
                       : track.localCatalogue->observedRecording);
            in.releaseId = track.localCatalogue->release;
        }
        in.allowNowPlaying1024 = isCur;
        in.tier = ArtworkSizing::canonicalTier(requestedDefaultPx, isCur);
        const bool isService = track.hasServiceSource() || isExtensionMedia(in.mediaUri);
        if (isService) {
            in.source = QStringLiteral("extension");
            if (const auto media = MediaRef::fromUri(track.path)) {
                in.extensionId = media->extensionId;
                in.subjectUri = media->toUri();
            } else if (track.extensionListing) {
                in.extensionId = track.extensionListing->ownerExtension;
            }
            in.connectionId = track.extensionConnectionId;
            in.subjectConnectionId = (track.isPublicExtensionListing() || track.extensionArtworkPublicFallback)
                ? QString{}
                : track.extensionConnectionId;
            in.artworkRef = track.extensionArtworkRef;
            in.sha256 = track.extensionArtworkSha256;
            in.artworkProvisional = track.extensionArtworkProvisional;
        } else {
            in.source = QStringLiteral("local");
            in.filePath = in.mediaUri;
            in.directory = !track.parentDir.isEmpty()
                ? TrackJson::publicPath(track.parentDir)
                : (!in.filePath.isEmpty() ? QFileInfo(in.filePath).absolutePath() : QString{});
        }
        return in;
    };

    QVector<ExplainInput> inputs;
    if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray()) {
        const QJsonArray rowsArr = args.value(QStringLiteral("rows")).toArray();
        const qsizetype count = std::min<qsizetype>(rowsArr.size(), limit);
        inputs.reserve(static_cast<int>(count));
        for (qsizetype i = 0; i < count; ++i) {
            if (!rowsArr.at(i).isObject()) continue;
            const QJsonObject obj = rowsArr.at(i).toObject();
            ExplainInput in;
            in.index = obj.value(QStringLiteral("index")).toInt(static_cast<int>(i));
            in.isCurrent = obj.value(QStringLiteral("is_current")).toBool(false);
            in.title = obj.value(QStringLiteral("title")).toString();
            in.mediaUri = obj.value(QStringLiteral("media_uri")).toString().trimmed();
            if (in.mediaUri.isEmpty()) in.mediaUri = obj.value(QStringLiteral("path")).toString().trimmed();
            in.artKey = obj.value(QStringLiteral("art_key")).toString().trimmed();
            if (in.artKey.isEmpty()) in.artKey = obj.value(QStringLiteral("key")).toString().trimmed();
            in.source = obj.value(QStringLiteral("source")).toString().trimmed().toLower();
            in.extensionId = obj.value(QStringLiteral("extension_id")).toString().trimmed();
            in.connectionId = obj.value(QStringLiteral("connection_id")).toString().trimmed();
            if (in.connectionId.isEmpty()) {
                in.connectionId = obj.value(QStringLiteral("extension_connection_id")).toString().trimmed();
            }
            in.subjectConnectionId = obj.value(QStringLiteral("is_public")).toBool(false)
                ? QString{}
                : obj.value(QStringLiteral("subject_connection_id")).toString(in.connectionId).trimmed();
            in.artworkRef = obj.value(QStringLiteral("artwork_ref")).toString().trimmed();
            if (in.artworkRef.isEmpty()) {
                in.artworkRef = obj.value(QStringLiteral("extension_artwork_ref")).toString().trimmed();
            }
            in.sha256 = obj.value(QStringLiteral("artwork_sha256")).toString().trimmed();
            if (in.sha256.isEmpty()) in.sha256 = obj.value(QStringLiteral("sha256")).toString().trimmed();
            if (in.sha256.isEmpty()) {
                in.sha256 = obj.value(QStringLiteral("extension_artwork_sha256")).toString().trimmed();
            }
            in.artworkProvisional = obj.value(QStringLiteral("ext_artwork_provisional")).toBool(
                obj.value(QStringLiteral("provisional")).toBool(false));
            in.listingId = obj.value(QStringLiteral("listing_id")).toString().trimmed();
            in.recordingId = obj.value(QStringLiteral("recording_id")).toString().trimmed();
            in.releaseId = obj.value(QStringLiteral("release_id")).toString().trimmed();
            in.filePath = obj.value(QStringLiteral("file_path")).toString();
            in.directory = obj.value(QStringLiteral("directory")).toString();
            in.allowNowPlaying1024 = in.isCurrent || obj.value(QStringLiteral("now_playing")).toBool(false);
            const int rowRequestedPx = obj.contains(QStringLiteral("tier"))
                ? parseClampedInt(obj, QStringLiteral("tier"), requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                : (obj.contains(QStringLiteral("requested_px"))
                       ? parseClampedInt(obj, QStringLiteral("requested_px"), requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                       : requestedDefaultPx);
            in.tier = ArtworkSizing::canonicalTier(rowRequestedPx, in.allowNowPlaying1024);

            if (in.artKey.startsWith(QLatin1String("core:"))) {
                const QString coreId = in.artKey.mid(5).trimmed();
                if (in.recordingId.isEmpty() && coreId.startsWith(QLatin1String("recording_"))) {
                    in.recordingId = coreId;
                }
                if (in.releaseId.isEmpty() && coreId.startsWith(QLatin1String("release_"))) {
                    in.releaseId = coreId;
                }
            }
            if (in.mediaUri.isEmpty() && in.artKey.startsWith(QLatin1String("muzaiten-ext:"))) {
                in.mediaUri = in.artKey;
            }
            if (!in.mediaUri.isEmpty()) {
                if (const auto media = MediaRef::fromUri(in.mediaUri)) {
                    if (in.extensionId.isEmpty()) in.extensionId = media->extensionId;
                    in.subjectUri = media->toUri();
                }
            }
            if (in.source.isEmpty()) {
                if (in.artKey.startsWith(QLatin1String("core:"))) {
                    in.source = QStringLiteral("core");
                } else if (!in.extensionId.isEmpty() || !in.artworkRef.isEmpty()
                           || isExtensionMedia(in.mediaUri)) {
                    in.source = QStringLiteral("extension");
                } else {
                    in.source = QStringLiteral("local");
                }
            }
            if (in.source == QLatin1String("local")) {
                if (in.filePath.isEmpty() && !isExtensionMedia(in.mediaUri)) in.filePath = in.mediaUri;
                if (in.directory.isEmpty() && !in.filePath.isEmpty()) {
                    const QFileInfo fi(in.filePath);
                    in.directory = fi.isDir() ? in.filePath : fi.absolutePath();
                }
            }
            if (obj.contains(QStringLiteral("client_status"))
                || obj.contains(QStringLiteral("client_fallback_kind"))
                || obj.contains(QStringLiteral("retry_frozen"))
                || obj.contains(QStringLiteral("skipped_empty_ref"))) {
                in.hasClientState = true;
                in.clientStatus = obj.value(QStringLiteral("client_status")).toString().trimmed().toLower();
                in.clientFallbackKind = obj.value(QStringLiteral("client_fallback_kind")).toString().trimmed().toLower();
                in.clientRetryFrozen = obj.value(QStringLiteral("retry_frozen")).toBool(
                    in.clientFallbackKind == QLatin1String("retry_frozen"));
                in.clientSkippedEmptyRef = obj.value(QStringLiteral("skipped_empty_ref")).toBool(
                    in.clientFallbackKind == QLatin1String("skipped_empty_ref"));
            }
            inputs.push_back(std::move(in));
        }
    } else if (m_core.m_player != nullptr) {
        const Track cur = m_core.m_player->currentTrack();
        const int curIdx = m_core.m_player->queueIndex();
        if (view == QLatin1String("current")) {
            if (!cur.path.isEmpty()) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
        } else {
            const auto &queue = m_core.m_player->queue();
            const int total = static_cast<int>(queue.size());
            const int start = std::clamp(offset, 0, total);
            const int end = std::min(total, start + limit);
            inputs.reserve((end - start) + 1);
            const bool curInWindow = !cur.path.isEmpty() && curIdx >= start && curIdx < end;
            if (!cur.path.isEmpty() && !curInWindow) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
            for (int i = start; i < end; ++i) {
                inputs.push_back(inputFromTrack(queue.at(i), i, i == curIdx));
            }
        }
    }

    // Attach latest reported client state snapshot (read-only lookup) when caller did not supply inline client state.
    const ClientTelemetryState *latestClient = nullptr;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->rows.isEmpty()) continue;
        if (latestClient == nullptr || it->updatedMs > latestClient->updatedMs) {
            latestClient = &it.value();
        }
    }
    if (latestClient != nullptr) {
        for (auto &in : inputs) {
            if (in.hasClientState) continue;
            for (const auto &crow : latestClient->rows) {
                const bool matchKey = !in.artKey.isEmpty() && !crow.artKey.isEmpty() && crow.artKey == in.artKey;
                const bool matchUri = !in.mediaUri.isEmpty() && !crow.mediaUri.isEmpty() && crow.mediaUri == in.mediaUri;
                const bool matchIdx = in.index >= 0 && crow.index == in.index
                    && (latestClient->view.isEmpty() || latestClient->view == view);
                if (matchKey || matchUri || matchIdx) {
                    in.hasClientState = true;
                    in.clientStatus = crow.clientStatus;
                    in.clientFallbackKind = crow.clientFallbackKind;
                    in.clientRetryFrozen = crow.retryFrozen;
                    in.clientSkippedEmptyRef = crow.skippedEmptyRef;
                    break;
                }
            }
        }
    }

    // Strictly side-effect-free handles: NEVER create ArtworkStore or mutate m_artworkSyncCoreReader.
    const muzaiten::artwork::ArtworkStore *store = m_artworkStore.get();
    std::optional<muzaiten::domain::CoreStore> tempCore;
    muzaiten::domain::CoreStore *corePtr = m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
    if (corePtr == nullptr && m_core.m_selectedHistory) {
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(m_core.m_selectedHistory->corePath())) {
            tempCore.emplace(std::move(*opened));
            corePtr = &*tempCore;
        }
    }

    const auto isKeyOrDedupInFlight = [&](const QString &artKey, const QString &mediaUri,
                                          const std::string &dedupKey) -> bool {
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            for (auto eit = cit->desired.cbegin(); eit != cit->desired.cend(); ++eit) {
                if (eit->item.resident || eit->completed) continue;
                if (!artKey.isEmpty() && eit.key() == artKey) return true;
                if (!mediaUri.isEmpty() && eit.key() == mediaUri) return true;
                if (!dedupKey.empty() && eit->item.storeDedupKey == dedupKey) return true;
            }
        }
        return false;
    };

    QJsonArray outRows;
    QHash<QString, int> reasonCounts;
    int readyCount = 0;
    int pendingCount = 0;
    int thumbhashOnlyCount = 0;
    int fallbackCount = 0;

    for (const auto &in : inputs) {
        const bool isService = (in.source == QLatin1String("extension")) || isExtensionMedia(in.mediaUri);
        const bool hasDirectExtRef = !in.artworkRef.isEmpty();

        bool metaCacheHit = false;
        bool metaCacheBlockedByPin = false;
        QString effectiveExtId = in.extensionId;
        QString effectiveRef = in.artworkRef;
        QString effectiveSha = in.sha256;
        bool effectiveProvisional = in.artworkProvisional;
        QString effectiveOwner = in.subjectConnectionId;
        QString effectiveListingId = in.listingId;
        QString effectiveRecordingId = in.recordingId;
        QString effectiveReleaseId = in.releaseId;

        if (isService && !hasDirectExtRef && !in.mediaUri.isEmpty()) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    in.mediaUri, in.connectionId, &metaCacheBlockedByPin)) {
                metaCacheHit = true;
                if (effectiveExtId.isEmpty()) effectiveExtId = hint->extensionId;
                effectiveRef = hint->artworkRef;
                effectiveProvisional = hint->provisional;
                effectiveOwner = hint->isPublic ? QString{}
                    : (hint->connectionId.isEmpty() ? in.connectionId : hint->connectionId);
                if (effectiveSha.isEmpty()) effectiveSha = hint->artworkSha256;
                if (effectiveListingId.isEmpty()) effectiveListingId = hint->listingId;
                if (effectiveRecordingId.isEmpty()) effectiveRecordingId = hint->recordingId;
                if (effectiveReleaseId.isEmpty()) effectiveReleaseId = hint->releaseId;
            }
        }

        QString effectiveArtKey = in.artKey;
        if (effectiveArtKey.isEmpty() && isService && (!effectiveRef.isEmpty() || !effectiveSha.isEmpty())) {
            effectiveArtKey = QStringLiteral("ext:") + hashHexShort(
                effectiveExtId + QLatin1Char('|') + in.connectionId + QLatin1Char('|')
                + effectiveRef + QLatin1Char('|') + effectiveSha);
        }

        bool extAliasHit = false;
        int extAliasTier = 0;
        bool extSubjectExactHit = false;
        bool extSubjectHit = false;
        int extSubjectTier = 0;
        int highestDiskTier = 0;
        bool localProbeHit = false;
        std::string dedupKey;
        bool negativeCached = false;

        if (isService) {
            const std::string extStd = effectiveExtId.toUtf8().toStdString();
            const std::string connStd = in.connectionId.toUtf8().toStdString();
            const auto request = coverRequest(effectiveExtId, effectiveOwner, in.subjectUri,
                                              effectiveRef, effectiveSha, effectiveProvisional);
            if (!effectiveExtId.isEmpty() && !effectiveRef.isEmpty()) {
                dedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                    extStd, connStd, request.artworkRef, request.sha256Hex, in.tier);
                negativeCached = m_extensionArtworkMisses.contains(extensionArtworkNegativeKey(
                    effectiveExtId, in.connectionId, effectiveRef, effectiveSha, in.tier));
            }
            if (store && !extStd.empty()) {
                const auto choice = store->selectExtension(request, in.tier, in.allowNowPlaying1024);
                const auto best = store->selectExtension(request, ArtworkSizing::kNowPlayingTier, true, true);
                const auto &hit = choice.probe.hit ? choice : best;
                if (hit.probe.hit) {
                    highestDiskTier = std::max(hit.probe.tier, best.probe.tier);
                    if (hit.fromSubject) {
                        extSubjectHit = true;
                        extSubjectTier = hit.probe.tier;
                        extSubjectExactHit = choice.probe.hit && !choice.needsValidation;
                    } else if (choice.probe.hit && !choice.needsValidation) {
                        extAliasHit = true;
                        extAliasTier = hit.probe.tier;
                    }
                }
            }
        } else if (in.source == QLatin1String("local")) {
            if (!in.directory.isEmpty() || !in.filePath.isEmpty()) {
                const std::string dirStd = QFile::encodeName(in.directory).toStdString();
                const std::string fileStd = QFile::encodeName(in.filePath).toStdString();
                dedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, fileStd, in.tier);
                const QString negKey = localArtworkNegativeKey(in.directory, in.filePath, in.tier);
                negativeCached = localArtworkMissCurrent(negKey, in.directory, in.filePath);
                if (store != nullptr) {
                    const auto probe = store->probeLocal(dirStd, fileStd, in.tier, in.allowNowPlaying1024);
                    localProbeHit = probe.hit;
                    if (probe.hit && !probe.contentId.empty()) {
                        highestDiskTier = std::max(highestDiskTier, probe.tier);
                        const auto maxProbe = store->probeByContentId(
                            probe.contentId, ArtworkSizing::kNowPlayingTier, true, true);
                        if (maxProbe.hit) highestDiskTier = std::max(highestDiskTier, maxProbe.tier);
                    } else {
                        for (const int t : {1024, 512, 256, 128, 64}) {
                            const auto p = store->probeLocal(dirStd, fileStd, t, t == 1024);
                            if (p.hit) {
                                highestDiskTier = std::max(highestDiskTier, p.tier);
                                break;
                            }
                        }
                    }
                }
            }
        }

        CoreArtworkLookup coreLookup;
        if (!effectiveRecordingId.isEmpty() || !effectiveReleaseId.isEmpty()) {
            coreLookup = resolveArtworkViaCoreReadOnly(
                corePtr, store, effectiveRecordingId, effectiveReleaseId,
                /*preferRelease=*/true, in.tier, in.allowNowPlaying1024, /*allowLowerTierFallback=*/true);
        }
        const bool coreDepictedHit = coreLookup.warmHit.hit;
        const int coreTier = coreDepictedHit ? coreLookup.warmHit.tier : 0;
        if (coreDepictedHit) {
            highestDiskTier = std::max(highestDiskTier, coreTier);
        }
        if (store != nullptr && !coreLookup.contentId.isEmpty()) {
            const auto maxCore = store->probeByContentId(
                coreLookup.contentId.toStdString(), ArtworkSizing::kNowPlayingTier, true, true);
            if (maxCore.hit) {
                highestDiskTier = std::max(highestDiskTier, maxCore.tier);
            }
        }
        const bool coreHasPlaceholder = !coreLookup.placeholderHex.isEmpty() || !coreLookup.paletteHex.isEmpty();
        const bool inFlight = isKeyOrDedupInFlight(effectiveArtKey, in.mediaUri, dedupKey);

        QString verdict;
        QString reasonCode;
        const auto missVerdict = [&]() -> QString {
            return coreHasPlaceholder ? QStringLiteral("thumbhash_only") : QStringLiteral("fallback");
        };

        if (in.hasClientState && in.clientStatus != QLatin1String("ready") && in.clientRetryFrozen) {
            verdict = missVerdict();
            reasonCode = QStringLiteral("miss_client_retry_frozen");
        } else if (in.hasClientState && in.clientStatus != QLatin1String("ready")
                   && in.clientSkippedEmptyRef && !hasDirectExtRef) {
            verdict = missVerdict();
            reasonCode = QStringLiteral("miss_client_skipped_empty_ref");
        } else if (isService) {
            if (hasDirectExtRef && extAliasHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_direct_ext_alias");
            } else if (!hasDirectExtRef && metaCacheHit && extAliasHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_via_meta_cache_alias");
            } else if (extSubjectExactHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_ext_subject_alias");
            } else if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (!hasDirectExtRef && !metaCacheHit) {
                verdict = missVerdict();
                reasonCode = metaCacheBlockedByPin
                    ? QStringLiteral("miss_meta_cache_pin_mismatch")
                    : QStringLiteral("miss_empty_ext_ref_and_no_cache");
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_negative_cached");
            } else if (m_core.m_extensions == nullptr) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_helper_unavailable");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            }
        } else if (in.source == QLatin1String("local")) {
            if (localProbeHit) {
                verdict = QStringLiteral("ready");
                reasonCode = QStringLiteral("ready_local_probe");
            } else if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_negative_cached");
            } else if ((in.filePath.isEmpty() || !QFileInfo::exists(in.filePath))
                       && (in.directory.isEmpty() || !QFileInfo::exists(in.directory))) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_local_file_missing");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            }
        } else {
            if (coreDepictedHit) {
                verdict = QStringLiteral("ready");
                reasonCode = (coreTier >= in.tier)
                    ? QStringLiteral("ready_core_exact")
                    : QStringLiteral("ready_core_lower_tier");
            } else if (inFlight) {
                verdict = QStringLiteral("pending");
                reasonCode = QStringLiteral("ready_in_flight_pending");
            } else if (!coreLookup.fallbackLocalPath.isEmpty()) {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_not_in_store_fetchable");
            } else {
                verdict = missVerdict();
                reasonCode = QStringLiteral("miss_empty_ext_ref_and_no_cache");
            }
        }

        if (verdict == QLatin1String("ready")) ++readyCount;
        else if (verdict == QLatin1String("pending")) ++pendingCount;
        else if (verdict == QLatin1String("thumbhash_only")) ++thumbhashOnlyCount;
        else ++fallbackCount;
        reasonCounts[reasonCode] = reasonCounts.value(reasonCode, 0) + 1;

        if (onlyMissing && verdict == QLatin1String("ready")) {
            continue;
        }

        QJsonObject rowObj{
            {QStringLiteral("index"), in.index},
            {QStringLiteral("is_current"), in.isCurrent},
            {QStringLiteral("title"), in.title},
            {QStringLiteral("media_uri"), in.mediaUri},
            {QStringLiteral("art_key"), effectiveArtKey},
            {QStringLiteral("listing_id"), effectiveListingId},
            {QStringLiteral("recording_id"), effectiveRecordingId},
            {QStringLiteral("release_id"), effectiveReleaseId},
            {QStringLiteral("requested_tier"), in.tier},
            {QStringLiteral("highest_disk_tier"), highestDiskTier},
            {QStringLiteral("has_ext_ref"), hasDirectExtRef},
            {QStringLiteral("meta_cache_hit"), metaCacheHit},
            {QStringLiteral("meta_cache_blocked_by_pin"), metaCacheBlockedByPin},
            {QStringLiteral("ext_alias_hit"), extAliasHit},
            {QStringLiteral("ext_alias_tier"), extAliasTier},
            {QStringLiteral("ext_subject_hit"), extSubjectHit},
            {QStringLiteral("ext_subject_tier"), extSubjectTier},
            {QStringLiteral("ext_subject_uri"), in.subjectUri},
            {QStringLiteral("ext_artwork_provisional"), effectiveProvisional},
            {QStringLiteral("core_depicted_hit"), coreDepictedHit},
            {QStringLiteral("core_tier"), coreTier},
            {QStringLiteral("core_has_placeholder"), coreHasPlaceholder},
            {QStringLiteral("negative_cached"), negativeCached},
            {QStringLiteral("in_flight"), inFlight},
            {QStringLiteral("verdict"), verdict},
            {QStringLiteral("reason_code"), reasonCode},
        };
        if (in.hasClientState) {
            if (!in.clientStatus.isEmpty()) {
                rowObj.insert(QStringLiteral("client_status"), in.clientStatus);
            }
            if (!in.clientFallbackKind.isEmpty()) {
                rowObj.insert(QStringLiteral("client_fallback_kind"), in.clientFallbackKind);
            }
        }
        outRows.append(std::move(rowObj));
    }

    QJsonObject reasonCountsObj;
    for (auto it = reasonCounts.cbegin(); it != reasonCounts.cend(); ++it) {
        reasonCountsObj.insert(it.key(), it.value());
    }

    return {
        {QStringLiteral("session_id"), m_telemetry.sessionId()},
        {QStringLiteral("debug_telemetry"), m_telemetry.enabled()},
        {QStringLiteral("view"), view},
        {QStringLiteral("requested_tier"), defaultTier},
        {QStringLiteral("only_missing"), onlyMissing},
        {QStringLiteral("total_inspected"), static_cast<int>(inputs.size())},
        {QStringLiteral("ready_count"), readyCount},
        {QStringLiteral("pending_count"), pendingCount},
        {QStringLiteral("thumbhash_only_count"), thumbhashOnlyCount},
        {QStringLiteral("fallback_count"), fallbackCount},
        {QStringLiteral("reason_counts"), reasonCountsObj},
        {QStringLiteral("rows"), outRows},
    };
}

bool RuntimeIpcV2::isLibraryScanActive() const
{
    return m_artworkScanHoldbackOverride
        || (m_core.m_scanService != nullptr && m_core.m_scanService->running());
}

void RuntimeIpcV2::resetArtworkEvidence()
{
    ++m_artworkEvidenceEpoch;
    m_artworkOriginals.clear();
    m_artworkEvidenceSources.clear();
    m_originalRecoveryAttempts.clear();
    m_localArtworkSources.clear();
    m_localArtworkEvidenceLookups.clear();
    m_deferredArtworkSigns.clear();
    m_submittedArtworkSignKeys.clear();
}

quint64 RuntimeIpcV2::retainArtworkOriginal(const PendingExtensionArtworkRequest &req,
                                            const std::vector<std::uint8_t> &bytes)
{
    if (req.subjectProvisional || req.subjectUri.isEmpty() || !m_core.m_selectedHistory
        || bytes.empty() || bytes.size() > kMaxArtworkSignBytes) return 0;
    // Charge staged originals before intake. A token alone cannot pin memory in a delayed callback.
    const auto token = ++m_nextArtworkOriginal;
    const auto charge = std::max<qsizetype>(64 * 1024, static_cast<qsizetype>(bytes.size()));
    m_artworkOriginals.insert(token, new std::vector<std::uint8_t>(bytes), charge);
    return token;
}

void RuntimeIpcV2::acceptExtensionArtwork(const PendingExtensionArtworkRequest &req,
                                           const std::string &digest, quint64 original)
{
    if (req.subjectUri.isEmpty() || req.subjectProvisional || digest.empty()) return;
    if (!original || !m_artworkOriginals.contains(original)) return;
    const auto ref = MediaRef::fromUri(req.subjectUri);
    if (!ref || ref->extensionId != req.extensionId) return;
    bool declaredPublic = false;
    if (!req.routeId.isEmpty()) {
        const auto route = m_catalogueRoutes.constFind(req.routeId);
        if (route == m_catalogueRoutes.cend() || route->extensionId != req.extensionId
            || req.catalogueSerial != (req.catalogueDetail ? route->lastDetailSerial : route->lastPageSerial)) return;
        const auto *item = route->artworkItem(req.artworkHandle, req.catalogueDetail);
        if (!item || !item->artwork) return;
        const auto meta = route->artworkMeta(req.artworkHandle, req.catalogueDetail);
        if (meta.subjectUri != req.subjectUri || meta.subjectConnectionId != req.subjectConnectionId) return;
        declaredPublic = req.subjectConnectionId.isEmpty() && item->artwork->ref == req.artworkRef
            && item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && item->listing && item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public;
    }
    const ArtworkSubject key{req.subjectUri, req.subjectConnectionId};
    if (const auto *prior = m_artworkEvidenceSources.object(key); prior && prior->original != original)
        m_artworkOriginals.remove(prior->original);
    m_artworkEvidenceSources.insert(key, new ArtworkEvidenceSource{original, digest, req.artworkRef, declaredPublic});
    reconcileExtensionArtwork(req.subjectUri, req.subjectConnectionId, digest);
}

void RuntimeIpcV2::recoverArtworkOriginal(const ArtworkSyncItem &item, const muzaiten::artwork::ProbeResult &probe)
{
    using namespace muzaiten::artwork;
    const auto &digest = probe.contentId;
    // Only a live, foreground catalogue read authorizes reacquisition.
    // Binding, export, prefetch and a bare on-disk alias cannot send requests.
    if (!m_core.m_selectedHistory || !m_core.m_extensions || m_shuttingDown
        || item.routeId.isEmpty() || item.artworkHandle.isEmpty() || !item.catalogueSerial
        || item.priority == Priority::Prefetch || item.subjectProvisional || item.subjectUri.isEmpty()
        || item.artworkRef.isEmpty() || !item.version || !item.version->current || digest.empty()) return;
    const ArtworkSubject key{item.subjectUri, item.subjectConnectionId};
    if (const auto *source = m_artworkEvidenceSources.object(key);
        source && source->digest == digest && m_artworkOriginals.contains(source->original)) return;
    if (const auto *attempt = m_originalRecoveryAttempts.object(key); attempt && *attempt == digest) return;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey owner{key.first, key.second.isEmpty() ? Scope::Public : Scope::Account,
                                      item.extensionId, key.second};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(owner.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend() || binding->recordingId.isEmpty()
        || binding->artworkProvisional || binding->artworkRefDead
        || (!binding->artworkRef.isEmpty() && binding->artworkRef != item.artworkRef)) return;
    // Permit one evidence-only request during idle bulk capacity.
    if (!m_queuedCatalogueArtwork.isEmpty()
        || m_activeCatalogueArtwork.size() >= ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots
        || std::ranges::any_of(m_activeCatalogueArtwork,
            [](const auto &req) { return !req.evidenceDigest.empty(); })) return;
    auto *core = ensureArtworkSyncCoreReader();
    if (!core) return;
    const auto recording = binding->recordingId.toStdString();
    const auto record = core->find(recording);
    if (!record || !*record) return;
    const auto held = core->resolveArtworkForSubject(recording, "", true);
    if (!held) return;
    m_originalRecoveryAttempts.insert(key, new std::string(digest));
    if (std::ranges::any_of(held->direct, [&](const auto &art) {
            return art.sha256Hex == digest && !art.placeholderBytes.empty() && !art.paletteBytes.empty();
        })) return;
    PendingExtensionArtworkRequest req;
    req.extensionId = item.extensionId;
    req.connectionId = item.connectionId;
    req.subjectUri = key.first;
    req.subjectConnectionId = key.second;
    req.routeId = item.routeId;
    req.artworkHandle = item.artworkHandle;
    req.catalogueSerial = item.catalogueSerial;
    req.catalogueDetail = item.catalogueDetail;
    req.artworkRef = req.requestedRef = item.artworkRef;
    req.epoch = m_artworkEvidenceEpoch;
    req.version = item.version;
    req.transport = artworkTransport(item.extensionId);
    req.priority = Priority::Prefetch;
    // The provider can serve different bytes for different requested sides.
    req.tier = probe.representationPx > 0 ? probe.representationPx : item.tier;
    req.evidenceDigest = digest;
    req.reply = [](const QJsonObject &) {};
    m_queuedCatalogueArtwork.push_back(std::move(req));
    pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::notifyExtensionArtworkBound(const QString &uri, const QString &owner)
{
    if (const auto *source = m_artworkEvidenceSources.object({uri, owner}))
        reconcileExtensionArtwork(uri, owner, source->digest);
}

void RuntimeIpcV2::reconcileExtensionArtwork(const QString &uri, const QString &owner,
                                            const std::string &digest)
{
    if (m_shuttingDown || uri.isEmpty() || digest.empty()) return;
    const ArtworkSubject subject{uri, owner};
    auto *source = m_artworkEvidenceSources.object(subject);
    if (!source || source->digest != digest || !source->original) return;
    if (!m_artworkOriginals.object(source->original)) {
        // Unavailable until another authorized delivery. A rendition is never an original.
        source->original = 0;
        return;
    }
    const auto media = MediaRef::fromUri(uri);
    if (!media) return;
    ArtworkSignJob job;
    job.origin = ArtworkSignJob::Origin::Extension;
    job.expectedSha256Hex = digest;
    job.extensionId = media->extensionId.toStdString();
    job.connectionId = owner.toStdString();
    job.artworkRef = source->ref.toStdString();
    job.subject = subject;
    job.declaredPublic = source->declaredPublic;
    job.routing = m_core.serviceRouting();
    if (!owner.isEmpty() && (!job.routing || !job.routing->connectionForAccountPin(media->extensionId, owner))) return;
    // Core IDs from a display request are hints. Only the exact metadata owner may supply a late binding.
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{uri, owner.isEmpty() ? Scope::Public : Scope::Account, media->extensionId, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(key.cacheKey());
    if (binding != m_core.m_extensionTrackMetaCache.cend()) {
        if (binding->artworkProvisional && binding->artworkRef == source->ref) return;
        job.recordingId = binding->recordingId.toStdString();
        job.listingId = binding->listingId.toStdString();
    }
    enqueuePostDeliveryArtworkSigning(std::move(job));
}

void RuntimeIpcV2::reconcileLocalArtwork(const QString &directory, const QString &path, const std::string &digest,
                                         int tier, const muzaiten::artwork::ResolveResult *source)
{
    if (m_shuttingDown || path.isEmpty() || digest.empty() || !m_core.m_selectedHistory) return;
    if (source) {
        using Kind = muzaiten::artwork::LocalArtSourceKind;
        if (source->localSourceKind == Kind::None || source->localSourcePath.empty()) return;
        ArtworkSignJob job;
        job.origin = source->localSourceKind == Kind::Embedded
            ? ArtworkSignJob::Origin::LocalEmbedded : ArtworkSignJob::Origin::LocalSidecar;
        job.expectedSha256Hex = digest;
        job.localSourcePath = source->localSourcePath;
        job.audioFilePath = QFile::encodeName(path).toStdString();
        m_localArtworkSources.insert(path, new ArtworkSignJob(job));
        enqueuePostDeliveryArtworkSigning(std::move(job));
        return;
    }
    if (const auto *cached = m_localArtworkSources.object(path); cached && cached->expectedSha256Hex == digest) {
        enqueuePostDeliveryArtworkSigning(*cached);
        return;
    }
    // A warm alias can outlive its source receipt. Recover only through the ordinary local worker.
    if (m_localArtworkEvidenceLookups.size() >= 64 || m_localArtworkEvidenceLookups.contains(path)) return;
    m_localArtworkEvidenceLookups.insert(path);
    const QPointer<RuntimeIpcV2> guard(this);
    const auto epoch = m_artworkEvidenceEpoch;
    const auto generation = m_artworkGeneration;
    ensureArtworkStore()->resolveLocalAsync(
        QFile::encodeName(directory).toStdString(), QFile::encodeName(path).toStdString(), tier, tier == 1024,
        muzaiten::artwork::Priority::Prefetch, false, false,
        [guard, directory, path, digest, tier, epoch, generation](muzaiten::artwork::ResolveResult result) {
            if (!guard) return;
            QMetaObject::invokeMethod(guard.data(), [guard, directory, path, digest, tier, epoch, generation,
                                                      result = std::move(result)] {
                if (!guard || guard->m_artworkEvidenceEpoch != epoch) return;
                guard->m_localArtworkEvidenceLookups.remove(path);
                if (generation == guard->m_artworkGeneration && result.contentId == digest
                    && result.status == muzaiten::artwork::ResolveStatus::Ready)
                    guard->reconcileLocalArtwork(directory, path, digest, tier, &result);
            }, Qt::QueuedConnection);
        });
}

bool RuntimeIpcV2::artworkProofCurrent(const PendingArtworkObservation &pending)
{
    if (!pending.proof) return true;
    const auto &job = *pending.proof;
    if (job.epoch != m_artworkEvidenceEpoch || !m_core.m_selectedHistory) return false;
    const auto &current = m_core.m_selectedHistory->corePath();
    if (job.corePath->filePath() != current.filePath()
        || job.corePath->generationId().text() != current.generationId().text()) return false;
    if (job.origin != ArtworkSignJob::Origin::Extension) {
        if (!job.sourceWitness || scanPathWitness(job.localSourcePath) != job.sourceWitness) return false;
        if (job.audioFilePath.empty()) return true;
        if (!job.audioWitness || scanPathWitness(job.audioFilePath) != job.audioWitness) return false;
        const auto *latest = m_localArtworkSources.object(QFile::decodeName(QByteArray::fromStdString(job.audioFilePath)));
        if (!latest || latest->localSourcePath != job.localSourcePath
            || latest->expectedSha256Hex != job.expectedSha256Hex) return false;
        if (job.generation == m_artworkGeneration) return true;
        // A library notification can cross the scan holdback. Resolve the current membership afresh.
        enqueuePostDeliveryArtworkSigning(*latest);
        return false;
    }
    if (job.subject.first.isEmpty()) return true;
    const auto *source = m_artworkEvidenceSources.object(job.subject);
    if (!source || source->digest != job.expectedSha256Hex || source->ref.toStdString() != job.artworkRef
        || source->declaredPublic != job.declaredPublic) return false;
    const auto &owner = job.subject.second;
    const auto ext = QString::fromStdString(job.extensionId);
    const auto routing = m_core.serviceRouting();
    if (!owner.isEmpty() && (!routing || !routing->connectionForAccountPin(ext, owner))) return false;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{job.subject.first, owner.isEmpty() ? Scope::Public : Scope::Account, ext, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.constFind(key.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend())
        return job.recordingId.empty() && job.listingId.empty();
    return !(binding->artworkProvisional && binding->artworkRef == source->ref)
        && (binding->recordingId.isEmpty() || binding->recordingId.toStdString() == pending.observation.recording)
        && (binding->listingId.isEmpty() || binding->listingId.toStdString() == pending.observation.listing);
}

void RuntimeIpcV2::releaseArtworkSignKey(const QString &dedupKey, bool markAccepted)
{
    if (dedupKey.isEmpty()) return;
    m_inFlightArtworkSignKeys.remove(dedupKey);
    if (markAccepted) {
        if (m_submittedArtworkSignKeys.size() > 8192) {
            m_submittedArtworkSignKeys.clear();
        }
        m_submittedArtworkSignKeys.insert(dedupKey);
        m_deferredArtworkSigns.remove(dedupKey);
    } else {
        m_deferredArtworkSigns.insert(dedupKey, new qint64(QDateTime::currentMSecsSinceEpoch() + 1000));
    }
}

void RuntimeIpcV2::enqueuePostDeliveryArtworkSigning(ArtworkSignJob job)
{
    if (m_shuttingDown || !m_core.m_selectedHistory || !m_core.m_catalogueOwner) return;
    if (job.expectedSha256Hex.empty()) return;

    job.epoch = m_artworkEvidenceEpoch;
    job.generation = m_artworkGeneration;
    job.corePath = std::make_shared<const muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath());
    // Link work includes the source and owner. Measurement work depends only on the exact input.
    const QJsonArray identity{
        QString::number(job.epoch), QString::number(job.generation), job.corePath->filePath(),
        QString::fromStdString(job.corePath->generationId().text()), static_cast<int>(job.origin),
        job.subject.first, job.subject.second, job.declaredPublic,
        QString::fromStdString(job.extensionId), QString::fromStdString(job.connectionId),
        QString::fromStdString(job.artworkRef),
        QString::fromStdString(job.recordingId), QString::fromStdString(job.releaseId),
        QString::fromStdString(job.listingId), QString::fromStdString(job.expectedSha256Hex),
        QString::fromLatin1(job.audioFilePath.data(), static_cast<qsizetype>(job.audioFilePath.size())),
        QString::fromLatin1(job.localSourcePath.data(), static_cast<qsizetype>(job.localSourcePath.size()))
    };
    const auto dedupKey = QString::fromLatin1(QCryptographicHash::hash(
        QJsonDocument(identity).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
    if (m_submittedArtworkSignKeys.contains(dedupKey) || m_inFlightArtworkSignKeys.contains(dedupKey)) return;
    if (const auto *retry = m_deferredArtworkSigns.object(dedupKey);
        retry && *retry > QDateTime::currentMSecsSinceEpoch()) return;
    job.dedupKey = dedupKey.toStdString();

    const std::vector<std::uint8_t> *original = nullptr;
    if (!job.subject.first.isEmpty()) {
        const auto *source = m_artworkEvidenceSources.object(job.subject);
        if (!source || !(original = m_artworkOriginals.object(source->original))) return;
    }
    const auto bytes = original ? original->size() : job.rawBytes.size();
    const QPointer<RuntimeIpcV2> guard(this);
    {
        std::scoped_lock lock(m_artworkSignMutex);
        if (m_artworkSignStopping || m_artworkSignQueue.size() >= kMaxArtworkSignQueue
            || bytes > kMaxArtworkSignBytes - m_artworkSignQueuedBytes
            || m_inFlightArtworkSignKeys.size() >= static_cast<qsizetype>(kMaxArtworkSignQueue) + 512) return;
        if (original) job.rawBytes = *original;
        m_artworkSignQueuedBytes += bytes;
        m_inFlightArtworkSignKeys.insert(dedupKey);
        if (!m_artworkSignWorker.joinable()) {
            m_artworkSignWorker = std::thread([this, guard] {
                artworkSignWorkerLoop(guard);
            });
        }
        m_artworkSignQueue.push_back(std::move(job));
    }
    m_artworkSignCv.notify_one();
}

void RuntimeIpcV2::artworkSignWorkerLoop(QPointer<RuntimeIpcV2> guard)
{
    // Best-effort low-priority scheduling so signing never competes with playback or UI.
#ifdef SCHED_BATCH
    struct sched_param sp{};
    (void)::pthread_setschedparam(::pthread_self(), SCHED_BATCH, &sp);
#endif
    (void)::setpriority(PRIO_PROCESS, 0, 10);

    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    QCache<QByteArray, muzaiten::artwork::ArtworkSignResult> measurements(512);
    std::optional<muzaiten::domain::CoreStore> coreReader;
    QString openCoreFilePath;
    std::string openCoreGeneration;

    const auto postReleaseKey = [&guard](const std::string &dedupKey, bool markAccepted) {
        if (!guard || dedupKey.empty()) return;
        const QString qKey = QString::fromStdString(dedupKey);
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, qKey, markAccepted]() {
                if (!guard || guard->m_shuttingDown) return;
                guard->releaseArtworkSignKey(qKey, markAccepted);
            },
            Qt::QueuedConnection);
    };

    bool coreReaderDirty = false;
    for (;;) {
        ArtworkSignJob job;
        std::string signerBinOverride;
        {
            std::unique_lock lock(m_artworkSignMutex);
            if (!m_artworkSignStopping && m_artworkSignQueue.empty() && coreReaderDirty) {
                coreReaderDirty = false;
                lock.unlock();
                if (coreReader) coreReader->shrinkMemory();
                muzaiten::AllocatorTuning::reclaimUnusedMemory();
                lock.lock();
            }
            m_artworkSignCv.wait(lock, [this] {
                return m_artworkSignStopping || !m_artworkSignQueue.empty();
            });
            if (m_artworkSignStopping) break;
            job = std::move(m_artworkSignQueue.front());
            m_artworkSignQueue.pop_front();
            m_artworkSignQueuedBytes -= job.rawBytes.size();
            signerBinOverride = m_artworkSignerBinOverride;
            coreReaderDirty = true;
        }

        if (!job.corePath) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        const QString targetCoreFile = job.corePath->filePath();
        const std::string targetCoreGen = job.corePath->generationId().text();
        if (!coreReader || openCoreFilePath != targetCoreFile || openCoreGeneration != targetCoreGen) {
            coreReader.reset();
            openCoreFilePath.clear();
            openCoreGeneration.clear();
            if (auto opened = muzaiten::domain::CoreStore::openReusableReader(*job.corePath)) {
                coreReader.emplace(std::move(*opened));
                openCoreFilePath = targetCoreFile;
                openCoreGeneration = targetCoreGen;
            }
        }
        if (!coreReader) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        auto isHeld = [&](const std::string &id, std::string_view prefix) -> bool {
            if (id.empty() || !id.starts_with(prefix)) return false;
            const auto found = coreReader->find(id);
            return found && found->has_value();
        };

        std::string heldRelease = job.releaseId;
        std::string heldRecording = job.recordingId;
        std::string heldListing = job.listingId;
        std::string heldFile;
        bool publicListing = false;
        if (job.origin != ArtworkSignJob::Origin::Extension) {
            job.sourceWitness = scanPathWitness(job.localSourcePath);
            if (!job.audioFilePath.empty()) {
                job.audioWitness = scanPathWitness(job.audioFilePath);
                const auto audioDir = std::filesystem::path(job.audioFilePath).parent_path();
                const auto artDir = std::filesystem::path(job.localSourcePath).parent_path();
                const bool sameAlbum = job.origin == ArtworkSignJob::Origin::LocalEmbedded
                    ? job.localSourcePath == job.audioFilePath
                    : (audioDir == artDir || audioDir == artDir.parent_path());
                if (!sameAlbum || !job.audioWitness) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
                // A path is only a locator. Require the current captured file and a single matching membership.
                bool ambiguous = false;
                const auto lookup = coreReader->visitLocalCatalogueFile(job.audioFilePath, std::nullopt,
                    [&](const muzaiten::domain::LocalDirectoryFile &file,
                        const std::vector<muzaiten::domain::LocalCatalogueFile::Membership> &memberships) {
                        if (file.pending || file.observed != *job.audioWitness) return;
                        for (const auto &m : memberships) {
                            const auto &recording = m.canonicalRecording.empty() ? m.recording : m.canonicalRecording;
                            const auto release = m.source.release.value_or("");
                            if (recording.empty() || (!job.recordingId.empty() && job.recordingId != recording)
                                || (!job.releaseId.empty() && job.releaseId != release)) continue;
                            // The same file can bind a recording directly and through an edition.
                            if (!heldFile.empty() && (recording != heldRecording
                                || (!release.empty() && !heldRelease.empty() && release != heldRelease)))
                                ambiguous = true;
                            heldFile = file.id;
                            heldRecording = recording;
                            if (!release.empty()) heldRelease = release;
                        }
                    });
                if (!lookup || ambiguous || heldFile.empty()) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
            }
            if (!job.sourceWitness) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
        } else if (!job.subject.first.isEmpty() && job.routing) {
            const auto ref = MediaRef::fromUri(job.subject.first);
            if (!ref) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            const auto match = resolveExtensionObservation(*coreReader, *job.routing, *ref, job.subject.second);
            using Scope = ExtensionCatalogue::ObservationScope;
            const auto scope = job.subject.second.isEmpty() ? Scope::Public : Scope::Account;
            if (match.collisionRefused || match.pairConflict
                || (match.found() && (match.scope != scope
                    || (!heldRecording.empty() && heldRecording != match.recordingId)
                    || (!heldListing.empty() && heldListing != match.listingId)))) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            if (match.found()) {
                heldRecording = match.recordingId;
                heldListing = match.listingId;
                publicListing = match.fromHeldListing && match.scope == Scope::Public;
            }
        }
        if (job.origin == ArtworkSignJob::Origin::Extension && !heldListing.empty()) {
            const auto rec = coreReader->recordingForHeldListing(heldListing);
            if (!rec || !*rec || (*rec)->empty() || (!heldRecording.empty() && heldRecording != **rec)) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            heldRecording = **rec;
        }
        if (!isHeld(heldRelease, "release_")) heldRelease.clear();
        if (!isHeld(heldRecording, "recording_")) heldRecording.clear();
        if (heldRelease.empty() && heldRecording.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        // Obtain untouched original raw bytes off the display path.
        std::vector<std::uint8_t> rawBytes;
        if (job.origin == ArtworkSignJob::Origin::Extension) {
            rawBytes = std::move(job.rawBytes);
        } else {
            const auto srcKind = (job.origin == ArtworkSignJob::Origin::LocalEmbedded)
                ? muzaiten::artwork::LocalArtSourceKind::Embedded
                : muzaiten::artwork::LocalArtSourceKind::Sidecar;
            rawBytes = muzaiten::artwork::ArtworkStore::readLocalArtworkSourceBytes(srcKind, job.localSourcePath);
        }
        if (rawBytes.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        const auto hash = QCryptographicHash::hash(
            QByteArrayView(reinterpret_cast<const char *>(rawBytes.data()), static_cast<qsizetype>(rawBytes.size())),
            QCryptographicHash::Sha256).toHex();
        if (hash.toStdString() != job.expectedSha256Hex) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        // A completed result also records negative PDQ eligibility (shape, balance or quality).
        const auto measurement = QByteArrayLiteral("pdq/2:placeholder/1:palette/1:") + hash;
        auto *measured = measurements.object(measurement);
        if (!measured) {
            if (!signer) {
                muzaiten::artwork::ArtworkSignerClient::Options opts;
                opts.binaryOverride = signerBinOverride;
                auto created = std::make_shared<muzaiten::artwork::ArtworkSignerClient>(std::move(opts));
                std::scoped_lock lock(m_artworkSignMutex);
                if (m_artworkSignStopping) break;
                m_artworkSigner = created;
                signer = std::move(created);
            }
            auto result = signer->sign(rawBytes);
            if (!result.ok || result.sha256Hex != job.expectedSha256Hex
                || result.placeholder.empty() || result.palette.empty()) {
                signer->shutdown();
                {
                    std::scoped_lock lock(m_artworkSignMutex);
                    if (m_artworkSigner == signer) m_artworkSigner.reset();
                }
                signer.reset();
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            measured = new muzaiten::artwork::ArtworkSignResult(std::move(result));
            measurements.insert(measurement, measured);
        }
        const auto &signedArt = *measured;

        muzaiten::domain::AdmitArtworkObservation obs;
        obs.recording = heldRecording;
        obs.release = heldRelease;
        obs.sha256 = signedArt.sha256;
        obs.width = signedArt.width;
        obs.height = signedArt.height;
        obs.format = signedArt.format;
        obs.pdq = signedArt.pdq2;
        obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
        obs.placeholder = signedArt.placeholder;
        obs.palette = signedArt.palette;
        obs.at = QDateTime::currentMSecsSinceEpoch();

        bool sourceValid = false;
        switch (job.origin) {
        case ArtworkSignJob::Origin::LocalEmbedded:
            if (!heldFile.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Embedded;
                obs.embeddedFile = heldFile;
                obs.embeddedPicture = 0;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::LocalSidecar:
            if (!job.localSourcePath.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Sidecar;
                obs.sidecarLocator = job.localSourcePath;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::Extension:
            if (!job.extensionId.empty()) {
                obs.service = job.extensionId;
                obs.listing = heldListing;
                const bool catalogue = publicListing && job.declaredPublic && job.connectionId.empty()
                    && !heldListing.empty() && !job.artworkRef.empty()
                    && job.artworkRef.find("://") == std::string::npos;
                if (catalogue) {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Catalogue;
                    obs.artworkKey = "sha256:" + signedArt.sha256Hex;
                } else {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Account;
                    const QJsonArray source{QString::fromStdString(job.extensionId), job.subject.first,
                        QString::fromStdString(job.connectionId), QString::fromStdString(job.artworkRef),
                        QString::fromStdString(job.expectedSha256Hex)};
                    obs.artworkKey = "sha256:" + QCryptographicHash::hash(
                        QJsonDocument(source).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex().toStdString();
                }
                sourceValid = true;
            }
            break;
        }
        if (!sourceValid) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        if (!guard) break;
        const QString qDedupKey = QString::fromStdString(job.dedupKey);
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, obs = std::move(obs), qDedupKey, proof = std::make_shared<ArtworkSignJob>(std::move(job))]() mutable {
                if (!guard || guard->m_shuttingDown) return;
                guard->onSignedArtworkObservationReady(std::move(obs), qDedupKey, std::move(proof));
            },
            Qt::QueuedConnection);
    }

    if (signer) {
        signer->shutdown();
    }
}

void RuntimeIpcV2::onSignedArtworkObservationReady(muzaiten::domain::AdmitArtworkObservation obs,
                                                   QString dedupKey,
                                                   std::shared_ptr<const ArtworkSignJob> proof)
{
    if (m_shuttingDown) return;
    if (m_pendingArtworkObservations.size() >= 512) {
        releaseArtworkSignKey(m_pendingArtworkObservations.front().dedupKey, false);
        m_pendingArtworkObservations.pop_front();
    }
    m_pendingArtworkObservations.push_back(PendingArtworkObservation{std::move(obs), std::move(dedupKey), false, std::move(proof)});
    maybeFlushSignedArtworkObservations();
}

void RuntimeIpcV2::maybeFlushSignedArtworkObservations()
{
    if (m_shuttingDown || m_pendingArtworkObservations.empty() || !m_core.m_catalogueOwner) {
        return;
    }
    // Hold back Core crystallization while an active library scan is running.
    if (isLibraryScanActive()) {
        if (m_artworkObservationFlushTimer != nullptr && m_artworkObservationFlushTimer->isActive()) {
            m_artworkObservationFlushTimer->stop();
        }
        return;
    }
    if (m_artworkObservationSubmitInFlight) {
        return;
    }
    if (m_pendingArtworkObservations.front().singleRetry
        || m_pendingArtworkObservations.size() >= kArtworkObservationImmediateThreshold) {
        if (m_artworkObservationFlushTimer != nullptr && m_artworkObservationFlushTimer->isActive()) {
            m_artworkObservationFlushTimer->stop();
        }
        flushSignedArtworkObservationsNow();
        return;
    }
    if (m_artworkObservationFlushTimer == nullptr) {
        m_artworkObservationFlushTimer = new QTimer(this);
        m_artworkObservationFlushTimer->setSingleShot(true);
        m_artworkObservationFlushTimer->setInterval(kArtworkObservationFlushDelayMs);
        connect(m_artworkObservationFlushTimer, &QTimer::timeout, this, &RuntimeIpcV2::flushSignedArtworkObservationsNow);
    }
    if (!m_artworkObservationFlushTimer->isActive()) {
        m_artworkObservationFlushTimer->start();
    }
}

void RuntimeIpcV2::flushSignedArtworkObservationsNow()
{
    if (m_shuttingDown || m_artworkObservationSubmitInFlight || m_pendingArtworkObservations.empty()
        || !m_core.m_catalogueOwner || isLibraryScanActive()) {
        return;
    }

    std::vector<PendingArtworkObservation> submitted;
    muzaiten::domain::AdmitArtworkObservations batch;

    while (!m_pendingArtworkObservations.empty()
           && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
        if (!submitted.empty() && m_pendingArtworkObservations.front().singleRetry) break;
        auto pending = std::move(m_pendingArtworkObservations.front());
        m_pendingArtworkObservations.pop_front();
        if (!artworkProofCurrent(pending)) {
            releaseArtworkSignKey(pending.dedupKey, false);
            continue;
        }
        batch.observations.push_back(pending.observation);
        submitted.push_back(std::move(pending));
        if (submitted.back().singleRetry) break;
    }

    if (batch.observations.empty()) {
        if (!m_pendingArtworkObservations.empty()) maybeFlushSignedArtworkObservations();
        return;
    }

    m_artworkObservationSubmitInFlight = true;
    const QPointer<RuntimeIpcV2> guard(this);
    (void)m_core.m_catalogueOwner->submit(
        this,
        muzaiten::domain::CoreCommand{
            QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            std::move(batch),
            {},
        },
        [guard, submitted = std::move(submitted)](
            muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> res) mutable {
            if (!guard) return;
            guard->m_artworkObservationSubmitInFlight = false;
            if (res.has_value()) {
                for (const auto &item : submitted) {
                    guard->releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/true);
                }
            } else if (submitted.size() > 1 && !guard->m_shuttingDown) {
                // One bad or stale observation must not drop the rest of the batch:
                // split and retry each observation individually.
                for (auto it = submitted.rbegin(); it != submitted.rend(); ++it) {
                    it->singleRetry = true;
                    guard->m_pendingArtworkObservations.push_front(std::move(*it));
                }
            } else {
                for (const auto &item : submitted) {
                    guard->releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/false);
                }
            }
            if (!guard->m_shuttingDown && !guard->m_pendingArtworkObservations.empty()) {
                guard->maybeFlushSignedArtworkObservations();
            } else if (!guard->m_shuttingDown) {
                guard->scheduleIdleMemoryTrim();
            }
        });
}

void RuntimeIpcV2::shutdownArtworkSigning()
{
    if (m_artworkObservationFlushTimer != nullptr) {
        m_artworkObservationFlushTimer->stop();
    }
    if (!m_core.m_shutdownStarted && !m_artworkObservationSubmitInFlight
        && !m_pendingArtworkObservations.empty() && m_core.m_catalogueOwner && !isLibraryScanActive()) {
        // Best-effort final flush if Core is still open and idle.
        muzaiten::domain::AdmitArtworkObservations batch;
        while (!m_pendingArtworkObservations.empty()
               && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
            if (artworkProofCurrent(m_pendingArtworkObservations.front()))
                batch.observations.push_back(std::move(m_pendingArtworkObservations.front().observation));
            m_pendingArtworkObservations.pop_front();
        }
        if (!batch.observations.empty()) {
            (void)m_core.m_catalogueOwner->submit(
                this,
                muzaiten::domain::CoreCommand{
                    QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
                    std::move(batch),
                    {},
                },
                {});
        }
    }
    m_pendingArtworkObservations.clear();
    m_inFlightArtworkSignKeys.clear();

    std::thread worker;
    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSignStopping = true;
        m_artworkSignQueue.clear();
        m_artworkSignQueuedBytes = 0;
        worker = std::move(m_artworkSignWorker);
        signer = m_artworkSigner;
    }
    m_artworkSignCv.notify_all();
    if (signer) {
        signer->cancelActive();
    }
    if (worker.joinable()) {
        worker.join();
    }
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSigner.reset();
    }
}

QJsonObject RuntimeIpcV2::handleArtworkCacheStatus()
{
    const auto st = ensureArtworkStore()->status();
    const QJsonObject payload = buildArtworkStatusJson(st);
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_usage")}, payload);
    return payload;
}

QJsonObject RuntimeIpcV2::handleArtworkCacheSetBudget(const QJsonObject &args)
{
    const QString mode = args.value(QStringLiteral("budget_mode")).toString().trimmed().toLower();
    const bool hasBudget = args.contains(QStringLiteral("budget_bytes"))
        || args.contains(QStringLiteral("fixed_budget_bytes"));
    if (!hasBudget && mode != QLatin1String("auto")) {
        return makeError(QStringLiteral("artwork-cache-set-budget needs \"budget_bytes\" or \"budget_mode\":\"auto\""),
                         QStringLiteral("invalid-request"));
    }
    qint64 requestedBudget = 0;
    if (mode != QLatin1String("auto")) {
        const QJsonValue val = args.contains(QStringLiteral("fixed_budget_bytes"))
            ? args.value(QStringLiteral("fixed_budget_bytes"))
            : args.value(QStringLiteral("budget_bytes"));
        requestedBudget = std::max<qint64>(0, val.toInteger(-1));
    }
    const qint64 storedBudget = requestedBudget > 0
        ? std::max<qint64>(requestedBudget, ArtworkSizing::kMinFixedBudgetBytes)
        : 0;
    if (m_core.m_state != nullptr) {
        m_core.m_state->setSetting(QStringLiteral("artwork.cacheBudgetBytes"), QString::number(storedBudget));
    }
    const auto st = ensureArtworkStore()->setFixedBudgetBytes(storedBudget);
    const QString budgetMode = st.isFixedBudget ? QStringLiteral("fixed") : QStringLiteral("auto");
    publishDomainEvent(QStringLiteral("artwork"), {QStringLiteral("cache_budget")}, {
        {QStringLiteral("budget_mode"), budgetMode},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
    });
    return {
        {QStringLiteral("budget_mode"), budgetMode},
        {QStringLiteral("fixed_budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("effective_budget_bytes"), static_cast<qint64>(st.effectiveBudgetBytes)},
        {QStringLiteral("auto_ceiling_bytes"), static_cast<qint64>(st.autoCeilingBytes)},
        {QStringLiteral("budget_bytes"), static_cast<qint64>(st.fixedBudgetBytes)},
        {QStringLiteral("automatic"), !st.isFixedBudget},
    };
}

QJsonObject RuntimeIpcV2::handleArtworkCacheClear()
{
    resetArtworkEvidence();
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    m_currentArtworkPath.clear();
    m_currentArtworkKey.clear();
    ++m_artworkGeneration;
    invalidateArtworkSync();

    // Preserve valid extensionArtworkRef values on metadata caches and live Queue while
    // resetting dead-ref flags and cached sha256 hints so open surfaces re-fetch cleanly.
    m_core.clearExtensionArtworkCacheHints();

    const int removedFiles = ensureArtworkStore()->clear();
    const auto helpers = m_core.m_extensions ? m_core.m_extensions->clearArtworkBlobCaches()
                                              : ExtensionHost::ArtworkClearRequests{};
    publishArtworkUpdatedEvent({}, {}, /*invalidated=*/true);
    QString message = QStringLiteral("Artwork cache cleared.");
    if (helpers.unavailable)
        message = QStringLiteral("Local artwork cleared. Some extension requests could not be saved.");
    else if (helpers.deferred)
        message = QStringLiteral("Local artwork cleared. Idle extensions will be asked on next use.");
    else if (helpers.sent)
        message = QStringLiteral("Local artwork cleared. Extension cleanup requested.");
    return {
        {QStringLiteral("message"), message},
        {QStringLiteral("extension_requests_sent"), helpers.sent},
        {QStringLiteral("extension_requests_deferred"), helpers.deferred},
        {QStringLiteral("extension_requests_unavailable"), helpers.unavailable},
        {QStringLiteral("cleared"), true},
        {QStringLiteral("removed_files"), removedFiles},
    };
}

// ============================================================================
// 4. Queue & Transport Extras
// ============================================================================

