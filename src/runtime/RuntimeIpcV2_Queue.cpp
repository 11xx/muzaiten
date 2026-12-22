#include "runtime/RuntimeIpcV2Internal.h"
#include "runtime/LocalFileError.h"

namespace {

using muzaiten::runtime_ipc_detail::absoluteFilePathQ;
using muzaiten::runtime_ipc_detail::completeBaseNameQ;
using muzaiten::runtime_ipc_detail::computeCollectionSlice;
using muzaiten::runtime_ipc_detail::fileNameQ;
using muzaiten::runtime_ipc_detail::formatEpochLocalYmdHm;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::pathExistsQ;
using muzaiten::runtime_ipc_detail::pathFileSizeQ;
using muzaiten::runtime_ipc_detail::pathIsFileQ;
using muzaiten::runtime_ipc_detail::pathIsReadableQ;
using muzaiten::runtime_ipc_detail::sha256HexQ;
using muzaiten::runtime_ipc_detail::trackSessionJson;

constexpr int kDefaultSnapshotLimit = 200;

QVector<QPair<QString, QString>> enumerateAlsaCardsFallback()
{
    QVector<QPair<QString, QString>> cards;
    const auto textOpt = muzaiten::native::readFileText("/proc/asound/cards");
    if (!textOpt) {
        return cards;
    }
    const QString text = QString::fromUtf8(textOpt->data(), static_cast<qsizetype>(textOpt->size()));
    for (const QString &line : text.split(QLatin1Char('\n'))) {
        qsizetype pos = 0;
        const qsizetype len = line.size();
        while (pos < len && line.at(pos).isSpace()) ++pos;
        const qsizetype digitStart = pos;
        while (pos < len && line.at(pos).isDigit()) ++pos;
        if (pos == digitStart) continue;
        const QString index = line.mid(digitStart, pos - digitStart);
        const qsizetype ws1 = pos;
        while (pos < len && line.at(pos).isSpace()) ++pos;
        if (pos == ws1 || pos >= len || line.at(pos) != u'[') continue;
        const qsizetype rbracket = line.indexOf(u']', pos + 1);
        if (rbracket < 0) continue;
        pos = rbracket + 1;
        while (pos < len && line.at(pos).isSpace()) ++pos;
        if (pos >= len || line.at(pos) != u':') continue;
        ++pos;
        while (pos < len && line.at(pos).isSpace()) ++pos;
        const qsizetype tokStart = pos;
        while (pos < len && !line.at(pos).isSpace()) ++pos;
        if (pos == tokStart) continue;
        const qsizetype ws2 = pos;
        while (pos < len && line.at(pos).isSpace()) ++pos;
        if (pos == ws2 || pos >= len || line.at(pos) != u'-') continue;
        ++pos;
        const qsizetype ws3 = pos;
        while (pos < len && line.at(pos).isSpace()) ++pos;
        if (pos == ws3 || pos >= len) continue;
        const QString name = line.mid(pos).trimmed();
        if (name.isEmpty()) continue;
        cards.append({name, QStringLiteral("hw:%1").arg(index)});
    }
    return cards;
}

QString outputRouteName(OutputStatus::Route route)
{
    switch (route) {
    case OutputStatus::Route::System: return QStringLiteral("system");
    case OutputStatus::Route::Preferred: return QStringLiteral("preferred");
    case OutputStatus::Route::Waiting: return QStringLiteral("waiting");
    case OutputStatus::Route::Fallback: return QStringLiteral("fallback");
    case OutputStatus::Route::Direct: return QStringLiteral("direct");
    case OutputStatus::Route::Unsupported: return QStringLiteral("unsupported");
    }
    return QStringLiteral("system");
}

qint64 parseSnapshotSavedAt(const QJsonObject &snap)
{
    qint64 savedAt = snap.value(QStringLiteral("savedAt")).toInteger(0);
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(snap.value(QStringLiteral("savedAt")).toDouble(0));
    }
    return savedAt;
}

QString compositeSnapshotKey(const QJsonObject &snap)
{
    return QStringLiteral("%1|%2|%3")
        .arg(snap.value(QStringLiteral("id")).toString(),
             QString::number(parseSnapshotSavedAt(snap)),
             snap.value(QStringLiteral("name")).toString());
}

QString synthesizeSnapshotName(const QJsonObject &snap, const QString &kind, qint64 savedAt, int ordinal)
{
    const QString explicitName = snap.value(QStringLiteral("name")).toString().trimmed();
    if (!explicitName.isEmpty()) return explicitName;

    const QString ts = savedAt > 0
        ? formatEpochLocalYmdHm(savedAt)
        : QString{};
    const QString source = snap.value(QStringLiteral("source")).toString().trimmed();
    if (kind == QLatin1String("radio") || kind == QLatin1String("radio_backlog") || source == QLatin1String("radio")) {
        return ts.isEmpty() ? QStringLiteral("Radio session") : QStringLiteral("Radio session %1").arg(ts);
    }
    if (kind == QLatin1String("previous")) {
        return ts.isEmpty() ? QStringLiteral("Previous queue") : QStringLiteral("Previous queue (%1)").arg(ts);
    }
    return ts.isEmpty()
        ? QStringLiteral("Saved queue #%1").arg(std::max(1, ordinal))
        : QStringLiteral("Saved queue (%1)").arg(ts);
}

QJsonObject normalizeSnapshotEntry(const QJsonObject &snap, const QString &kind, int ordinal = 1)
{
    QString key = snap.value(QStringLiteral("key")).toString();
    const QString id = snap.value(QStringLiteral("id")).toString();
    if (key.isEmpty()) key = id;
    const qint64 savedAt = parseSnapshotSavedAt(snap);
    const int currentIndex = snap.contains(QStringLiteral("index"))
        ? snap.value(QStringLiteral("index")).toInt(-1)
        : snap.value(QStringLiteral("currentIndex")).toInt(-1);
    const QJsonArray tracks = snap.value(QStringLiteral("tracks")).toArray();
    return {
        {QStringLiteral("key"), key},
        {QStringLiteral("id"), id.isEmpty() ? key : id},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("name"), synthesizeSnapshotName(snap, kind, savedAt, ordinal)},
        {QStringLiteral("source"), snap.value(QStringLiteral("source")).toString()},
        {QStringLiteral("source_kind"), snap.value(QStringLiteral("sourceKind")).toString()},
        {QStringLiteral("source_name"), snap.value(QStringLiteral("sourceName")).toString()},
        {QStringLiteral("saved_at"), savedAt},
        {QStringLiteral("current_index"), currentIndex},
        {QStringLiteral("track_count"), static_cast<int>(tracks.size())},
    };
}


QString reviewToken(const muzaiten::domain::RatingReviewRow &row)
{
    const QJsonArray identity{
        static_cast<qint64>(row.target.id), QString::fromStdString(row.target.file), static_cast<int>(row.target.state),
        QString::fromStdString(row.attempt.value_or(std::string{})), static_cast<qint64>(row.version.value_or(0)),
        QString::fromStdString(row.recording), QString::fromStdString(row.edit),
        QString::fromLatin1(row.observedBasis.toBase64()),
        row.difference ? QString::fromLatin1(row.difference->basis.toBase64()) : QString{},
    };
    return sha256HexQ(QJsonDocument(identity).toJson(QJsonDocument::Compact));
}

bool canResolveRatingRow(const muzaiten::domain::RatingReviewRow &row, bool apply)
{
    using State = muzaiten::domain::RatingIntentState;
    switch (row.target.state) {
    case State::Published:
    case State::Matching:
    case State::Superseded:
    case State::ExternalConflict:
    case State::Ineligible:
        return false;
    default:
        return apply ? row.target.state != State::Pending && row.version.has_value()
                     : row.target.state != State::Cancelled;
    }
}

QJsonObject ratingReviewRowJson(const muzaiten::domain::RatingReviewRow &row)
{
    return {
        {QStringLiteral("id"), static_cast<qint64>(row.target.id)},
        {QStringLiteral("token"), reviewToken(row)},
        {QStringLiteral("path"), QString::fromUtf8(row.path.data(), static_cast<qsizetype>(row.path.size()))},
        {QStringLiteral("file"), QString::fromStdString(row.target.file)},
        {QStringLiteral("recording"), QString::fromStdString(row.recording)},
        {QStringLiteral("title"), row.title},
        {QStringLiteral("observation"), row.observation},
        {QStringLiteral("binding"), row.binding},
        {QStringLiteral("intended_fields"), row.intendedFields},
        {QStringLiteral("intended_rating"), row.intended ? QJsonValue(*row.intended) : QJsonValue()},
        {QStringLiteral("observed_rating"), row.observed ? QJsonValue(*row.observed) : QJsonValue()},
        {QStringLiteral("observed_missing"), row.observedMissing},
        {QStringLiteral("can_apply"), canResolveRatingRow(row, true)},
        {QStringLiteral("can_keep_file"), canResolveRatingRow(row, false)},
    };
}


} // namespace

bool RuntimeIpcV2::parseTracksOrPathsArg(const QJsonObject &args, QVector<Track> &out, QString &errOut) const
{
    if (args.contains(QStringLiteral("tracks")) && args.value(QStringLiteral("tracks")).isArray()) {
        for (const auto &item : args.value(QStringLiteral("tracks")).toArray()) {
            if (!item.isObject()) {
                errOut = QStringLiteral("Each track entry must be an object");
                return false;
            }
            const QJsonObject tObj = item.toObject();
            Track t;
            t.path = tObj.value(QStringLiteral("path")).toString();
            if (t.path.isEmpty()) {
                errOut = QStringLiteral("Track entry requires a non-empty \"path\"");
                return false;
            }
            t.title = tObj.value(QStringLiteral("title")).toString();
            if (t.title.isEmpty()) t.title = completeBaseNameQ(t.path);
            t.artistName = tObj.value(QStringLiteral("artist")).toString();
            t.albumTitle = tObj.value(QStringLiteral("album")).toString();
            t.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(0));
            t.queueOccurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
            t.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();
            out.push_back(std::move(t));
        }
        return true;
    }
    if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        const auto sources = m_core.radioSources();
        for (const auto &item : args.value(QStringLiteral("paths")).toArray()) {
            const QString p = item.toString();
            if (p.isEmpty()) continue;
            if (isExtensionMedia(p)) {
                if (!MediaRef::fromUri(p)) {
                    errOut = QStringLiteral("A requested queue file is unavailable");
                    return false;
                }
                Track t;
                t.path = p;
                out.push_back(std::move(t));
                continue;
            }
            Track t = m_core.ipcPathTrack(sources, p);
            if (t.path.isEmpty() && !m_core.m_selectedHistory && pathExistsQ(p)) {
                t.path = absoluteFilePathQ(p);
                t.title = completeBaseNameQ(t.path);
            }
            if (!t.path.isEmpty()) out.push_back(std::move(t));
        }
        return true;
    }
    errOut = QStringLiteral("Expected \"tracks\" or \"paths\" array");
    return false;
}

QJsonObject RuntimeIpcV2::handleQueuePlayNext(const QJsonObject &args, const QString &effectiveActor)
{
    const auto ephemeralArg = args.value(QStringLiteral("ephemeral"));
    if (!ephemeralArg.isUndefined() && !ephemeralArg.isBool()) {
        return makeError(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
    }
    const bool ephemeral = ephemeralArg.toBool();
    const auto commitPlayNext = [this, ephemeral, effectiveActor](QVector<Track> tracks) -> QJsonObject {
        m_core.hydrateExtensionTracks(tracks);
        if (m_core.m_selectedHistory && !std::ranges::all_of(tracks, &AppCore::isAdmittedCoreTrack)) {
            return makeError(QStringLiteral("A requested track cannot be queued"), QStringLiteral("invalid-request"));
        }
        const int beforeSize = static_cast<int>(m_core.m_player->queue().size());
        const int queueIdx = m_core.m_player->queueIndex();
        const int playNextIdx = m_core.m_player->playNextInsertIndex();
        const int insertPos = (queueIdx < 0 || beforeSize == 0)
            ? beforeSize
            : std::clamp(playNextIdx > queueIdx && playNextIdx <= beforeSize ? playNextIdx : queueIdx + 1,
                         0, beforeSize);
        QJsonArray addedIds;
        if (ephemeral && m_core.m_queueSession) {
            addedIds = QJsonArray::fromStringList(m_core.m_queueSession->enqueueEphemeral(tracks, true, effectiveActor));
        } else {
            m_core.m_player->playTracksNext(tracks, effectiveActor);
            const auto &q = m_core.m_player->queue();
            const int actuallyAdded = std::max(0, static_cast<int>(q.size()) - beforeSize);
            for (int i = insertPos; i < std::min<int>(insertPos + actuallyAdded, static_cast<int>(q.size())); ++i) {
                addedIds.append(q.at(i).queueOccurrenceId);
            }
        }
        m_core.scheduleExtensionQueueBackfill();
        return {
            {QStringLiteral("status"), m_core.ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
            {QStringLiteral("added"), static_cast<int>(addedIds.size())},
            {QStringLiteral("occurrence_ids"), addedIds},
            {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
            {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
        };
    };

    if (!m_core.m_selectedHistory) {
        QVector<Track> tracks;
        QString err;
        if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
        if (tracks.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));
        return commitPlayNext(std::move(tracks));
    }

    if (args.contains(QStringLiteral("tracks")) && args.contains(QStringLiteral("paths"))) {
        return makeError(QStringLiteral("Supply either tracks or paths"));
    }

    struct RawTrackOverrides {
        QString title;
        QString artist;
        QString album;
        std::optional<qint64> durationMs;
        QString occurrenceId;
        QString extensionConnectionId;
    };
    const auto applyTrackOverrides = [](Track base, const RawTrackOverrides &ov) {
        if (!ov.title.isEmpty()) base.title = ov.title;
        if (!ov.artist.isEmpty()) base.artistName = ov.artist;
        if (!ov.album.isEmpty()) base.albumTitle = ov.album;
        if (ov.durationMs) base.durationMs = *ov.durationMs;
        if (!ov.occurrenceId.isEmpty()) base.queueOccurrenceId = ov.occurrenceId;
        if (!ov.extensionConnectionId.isEmpty()) base.extensionConnectionId = ov.extensionConnectionId;
        return base;
    };

    const auto sources = m_core.radioSources();
    QVector<std::optional<Track>> resolved;
    QHash<qsizetype, RawTrackOverrides> overridesBySlot;
    QStringList unmanagedPaths;
    QHash<QString, QVector<qsizetype>> unmanagedSlots;

    if (args.contains(QStringLiteral("tracks")) && args.value(QStringLiteral("tracks")).isArray()) {
        for (const auto &item : args.value(QStringLiteral("tracks")).toArray()) {
            if (!item.isObject()) return makeError(QStringLiteral("Each track entry must be an object"));
            const QJsonObject tObj = item.toObject();
            const QString path = tObj.value(QStringLiteral("path")).toString();
            if (path.isEmpty()) return makeError(QStringLiteral("Track entry requires a non-empty \"path\""));
            RawTrackOverrides ov;
            ov.title = tObj.value(QStringLiteral("title")).toString();
            ov.artist = tObj.value(QStringLiteral("artist")).toString();
            ov.album = tObj.value(QStringLiteral("album")).toString();
            if (tObj.contains(QStringLiteral("duration_ms"))) {
                ov.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(0));
            }
            ov.occurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
            ov.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();

            if (isExtensionMedia(path)) {
                if (!MediaRef::fromUri(path)) {
                    return makeError(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t;
                t.path = path;
                t.title = ov.title.isEmpty() ? completeBaseNameQ(path) : ov.title;
                t.artistName = ov.artist;
                t.albumTitle = ov.album;
                t.durationMs = ov.durationMs.value_or(0);
                t.queueOccurrenceId = ov.occurrenceId;
                t.extensionConnectionId = ov.extensionConnectionId;
                resolved.push_back(std::move(t));
                continue;
            }
            if (path.contains(QChar::Null) || TrackJson::publicPath(path) != path
                || !pathIsFileQ(path) || !pathIsReadableQ(path)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            Track known = m_core.ipcPathTrack(sources, path);
            if (!known.path.isEmpty()) {
                resolved.push_back(applyTrackOverrides(std::move(known), ov));
            } else {
                const qsizetype slot = resolved.size();
                resolved.push_back(std::nullopt);
                overridesBySlot.insert(slot, std::move(ov));
                auto &slotIndices = unmanagedSlots[path];
                if (slotIndices.isEmpty()) unmanagedPaths.push_back(path);
                slotIndices.push_back(slot);
            }
        }
    } else if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
        for (const auto &item : args.value(QStringLiteral("paths")).toArray()) {
            const QString p = item.toString();
            if (p.isEmpty() || p.contains(QChar::Null)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            if (isExtensionMedia(p)) {
                if (!MediaRef::fromUri(p)) {
                    return makeError(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t;
                t.path = p;
                resolved.push_back(std::move(t));
                continue;
            }
            if (TrackJson::publicPath(p) != p || !pathIsFileQ(p) || !pathIsReadableQ(p)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            Track known = m_core.ipcPathTrack(sources, p);
            if (!known.path.isEmpty()) {
                resolved.push_back(std::move(known));
            } else {
                const qsizetype slot = resolved.size();
                resolved.push_back(std::nullopt);
                auto &slotIndices = unmanagedSlots[p];
                if (slotIndices.isEmpty()) unmanagedPaths.push_back(p);
                slotIndices.push_back(slot);
            }
        }
    } else {
        return makeError(QStringLiteral("Expected \"tracks\" or \"paths\" array"));
    }

    if (resolved.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));

    if (!unmanagedPaths.isEmpty()) {
        if (!m_core.m_ipc) return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        auto ipcCancel = std::make_shared<std::atomic_bool>(false);
        auto deferred = m_core.m_ipc->deferReply([ipcCancel] {
            ipcCancel->store(true, std::memory_order_release);
        });
        if (!deferred) {
            if (m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        const QStringList requestedUnmanaged = unmanagedPaths;
        m_core.admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
            [this, ipcCancel, deferred = std::move(deferred), commitPlayNext, applyTrackOverrides,
             resolved = std::move(resolved), overridesBySlot = std::move(overridesBySlot),
             requestedUnmanaged, unmanagedSlots = std::move(unmanagedSlots)](AppCore::LocalFileAdmissionResult admitted) mutable {
                if (ipcCancel->load(std::memory_order_acquire)) return;
                if (m_core.m_shutdownStarted) {
                    deferred(makeError(QStringLiteral("Runtime is shutting down")));
                    return;
                }
                QString firstError = admitted.error;
                for (qsizetype k = 0; k < requestedUnmanaged.size(); ++k) {
                    const bool ok = k < admitted.items.size() && admitted.items[k].track.has_value()
                        && !admitted.items[k].track->path.isEmpty();
                    if (!ok) {
                        if (firstError.isEmpty() && k < admitted.items.size() && !admitted.items[k].error.isEmpty()) {
                            firstError = admitted.items[k].error;
                        }
                        deferred(makeError(LocalFileError::formatPlaybackError(resolved.size(), firstError)));
                        return;
                    }
                    const Track &admittedTrack = *admitted.items[k].track;
                    for (const qsizetype slot : unmanagedSlots.value(requestedUnmanaged.at(k))) {
                        if (const auto ovIt = overridesBySlot.constFind(slot); ovIt != overridesBySlot.cend()) {
                            resolved[slot] = applyTrackOverrides(admittedTrack, ovIt.value());
                        } else {
                            resolved[slot] = admittedTrack;
                        }
                    }
                }
                QVector<Track> merged;
                merged.reserve(resolved.size());
                for (auto &slot : resolved) {
                    if (!slot || slot->path.isEmpty()) {
                        deferred(makeError(QStringLiteral("A requested queue file is unavailable")));
                        return;
                    }
                    merged.push_back(std::move(*slot));
                }
                deferred(commitPlayNext(std::move(merged)));
            },
            [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
        return {};
    }

    QVector<Track> tracks;
    tracks.reserve(resolved.size());
    for (auto &slot : resolved) {
        if (slot && !slot->path.isEmpty()) tracks.push_back(std::move(*slot));
    }
    return commitPlayNext(std::move(tracks));
}

QJsonObject RuntimeIpcV2::handleQueueDeduplicate(const QString &effectiveActor)
{
    const int removed = m_core.m_player->deduplicateQueue(effectiveActor);
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("removed"), removed},
        {QStringLiteral("undo_depth"), m_core.m_player->undoDepthForActor(effectiveActor)},
    };
}

QJsonObject RuntimeIpcV2::handleQueueCollapsePlayNext()
{
    m_core.m_player->collapsePlayNext();
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
        {QStringLiteral("play_next_insert_index"), m_core.m_player->playNextInsertIndex()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetAutoplay(const QJsonObject &args)
{
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-autoplay needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setQueueAutoplay(args.value(QStringLiteral("enabled")).toBool());
    return {
        {QStringLiteral("enabled"), m_core.queueAutoplay()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetAutoplaySource(const QJsonObject &args)
{
    const auto sourceVal = args.value(QStringLiteral("source"));
    if (!sourceVal.isString()) {
        return makeError(QStringLiteral("queue-set-autoplay-source needs string \"source\""),
                         QStringLiteral("invalid-request"));
    }
    QString err;
    if (!m_core.setQueueAutoplaySource(sourceVal.toString(), &err)) {
        return makeError(err.isEmpty() ? QStringLiteral("Invalid Autoplay source") : err,
                         QStringLiteral("invalid-request"));
    }
    return {
        {QStringLiteral("source"), m_core.queueAutoplayPreference()},
        {QStringLiteral("queue_autoplay_preference"), m_core.queueAutoplayPreference()},
        {QStringLiteral("queue_autoplay_source"), m_core.queueAutoplaySource()},
        {QStringLiteral("queue_autoplay_source_id"), m_core.queueAutoplaySourceId()},
        {QStringLiteral("queue_autoplay_label"), m_core.queueAutoplayLabel()},
        {QStringLiteral("queue_autoplay_reason"), m_core.queueAutoplayReason()},
        {QStringLiteral("queue_autoplay_sources"), m_core.queueAutoplaySourcesJson()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueuePlayConfig(const QJsonObject &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const auto itemsVal = args.value(QStringLiteral("items"));
    const auto collectionsVal = args.value(QStringLiteral("collections"));
    const auto parseMode = [](const QJsonValue &val, QString &out) -> bool {
        if (!val.isString()) return false;
        const QString norm = val.toString().trimmed().toLower();
        if (norm != QLatin1String("append") && norm != QLatin1String("replace")) return false;
        out = norm;
        return true;
    };
    QString newItems;
    QString newCollections;
    if (!itemsVal.isUndefined() && !parseMode(itemsVal, newItems)) {
        return makeError(QStringLiteral("items must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (!collectionsVal.isUndefined() && !parseMode(collectionsVal, newCollections)) {
        return makeError(QStringLiteral("collections must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (!itemsVal.isUndefined()) {
        m_core.m_state->setSetting(QStringLiteral("queue.play.items"), newItems);
    }
    if (!collectionsVal.isUndefined()) {
        m_core.m_state->setSetting(QStringLiteral("queue.play.collections"), newCollections);
    }
    const QJsonObject cfg = m_core.queuePlayConfigJson();
    if (!itemsVal.isUndefined() || !collectionsVal.isUndefined()) {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("queue_play_config")},
                           {{QStringLiteral("queue_play_config"), cfg}});
    }
    return {
        {QStringLiteral("queue_play_config"), cfg},
        {QStringLiteral("items"), cfg.value(QStringLiteral("items"))},
        {QStringLiteral("collections"), cfg.value(QStringLiteral("collections"))},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSetLiveMirror(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    if (!args.value(QStringLiteral("enabled")).isBool()) {
        return makeError(QStringLiteral("queue-set-live-mirror needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enabled = args.value(QStringLiteral("enabled")).toBool();
    m_core.m_queueSession->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    return {
        {QStringLiteral("enabled"), m_core.m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleQueueLoadMore(const QJsonObject &args)
{
    if (args.contains(QStringLiteral("paging")) && !args.value(QStringLiteral("paging")).isBool())
        return makeError(QStringLiteral("paging must be a boolean"), QStringLiteral("invalid-request"));
    if (!args.value(QStringLiteral("paging")).toBool() || m_core.queueContinuationKind() == QLatin1String("finite")) {
        m_core.requestMoreDynamicQueueTracks();
    }
    return {
        {QStringLiteral("queue_continuation_kind"), m_core.queueContinuationKind()},
        {QStringLiteral("queue_can_generate"), m_core.queueCanGenerate()},
        {QStringLiteral("queue_autoplay_source"), m_core.queueAutoplaySource()},
        {QStringLiteral("queue_autoplay_source_id"), m_core.queueAutoplaySourceId()},
        {QStringLiteral("queue_autoplay_preference"), m_core.queueAutoplayPreference()},
        {QStringLiteral("queue_autoplay_label"), m_core.queueAutoplayLabel()},
        {QStringLiteral("queue_autoplay_reason"), m_core.queueAutoplayReason()},
        {QStringLiteral("queue_autoplay_sources"), m_core.queueAutoplaySourcesJson()},
        {QStringLiteral("queue_autoplay_run"), m_core.queueAutoplayRun()},
        {QStringLiteral("queue_generated_start_index"), m_core.queueGeneratedStartIndex()},
        {QStringLiteral("has_more"), m_core.dynamicQueueHasMore()},
        {QStringLiteral("loading"), m_core.dynamicQueueLoading()},
        {QStringLiteral("generated"), m_core.dynamicQueueIsGenerated()},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}


QJsonObject RuntimeIpcV2::stopAfterStatusJson() const
{
    if (m_core.m_player == nullptr) {
        return {
            {QStringLiteral("active"), false},
            {QStringLiteral("mode"), QStringLiteral("off")},
            {QStringLiteral("kind"), QStringLiteral("none")},
            {QStringLiteral("remaining"), 0},
            {QStringLiteral("remaining_tracks"), 0},
            {QStringLiteral("remaining_ms"), 0},
            {QStringLiteral("status"), m_core.ipcStatus()},
        };
    }
    const auto sa = m_core.m_player->stopAfterStatus();
    QString kind = QStringLiteral("none");
    QString mode = QStringLiteral("off");
    int remaining = 0;
    if (sa.mode == PlayerCore::StopAfterMode::Deadline) {
        kind = QStringLiteral("minutes");
        mode = QStringLiteral("minutes");
        remaining = static_cast<int>((std::max<qint64>(0, sa.remainingMs) + 59999) / 60000);
    } else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) {
        kind = QStringLiteral("completions");
        remaining = sa.remainingCompletions;
        if (m_stopAfterModeLabel == QLatin1String("current")
            || m_stopAfterModeLabel == QLatin1String("count")
            || m_stopAfterModeLabel == QLatin1String("album")
            || m_stopAfterModeLabel == QLatin1String("end")) {
            mode = m_stopAfterModeLabel;
        } else {
            mode = sa.remainingCompletions == 1 ? QStringLiteral("current") : QStringLiteral("count");
        }
    }
    return {
        {QStringLiteral("active"), sa.mode != PlayerCore::StopAfterMode::None},
        {QStringLiteral("mode"), mode},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("remaining"), remaining},
        {QStringLiteral("remaining_tracks"), sa.remainingCompletions},
        {QStringLiteral("remaining_ms"), sa.remainingMs},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handlePlaybackSpectrum(const QJsonObject &args)
{
    using namespace Qt::StringLiterals;
    const auto unavailable = [] { return QJsonObject{{u"available"_s, false}}; };
    const auto *player = m_core.m_player;
    const auto occurrence = args.value(u"occurrence_id"_s).toString();
    const auto instance = args.value(u"play_instance_id"_s).toString();
    if (!player || !player->backend() || occurrence.isEmpty() || instance.isEmpty()
        || occurrence != player->currentOccurrenceId() || occurrence != player->playInstanceOccurrenceId()
        || instance != player->playInstanceId() || player->timebaseSnapshot().rate <= 0
        || player->backend()->state() != PlaybackBackend::State::Playing) {
        return unavailable();
    }

    const auto frame = player->backend()->audioAnalysis();
    if (!frame.available || !frame.sequence) return unavailable();

    // Four decimal places bound the JSON payload without losing visible movement.
    QJsonArray bands;
    for (float band : frame.bands) bands.append(std::round(band * 10000.0) / 10000.0);
    return {
        {u"available"_s, true},
        {u"occurrence_id"_s, occurrence},
        {u"play_instance_id"_s, instance},
        {u"sequence"_s, static_cast<qint64>(frame.sequence)},
        {u"bands"_s, bands},
        {u"level"_s, frame.level},
        {u"peak"_s, frame.peak},
    };
}

QJsonObject RuntimeIpcV2::handleStopAfterStatus()
{
    return stopAfterStatusJson();
}

QJsonObject RuntimeIpcV2::handleStopAfterSet(const QJsonObject &args)
{
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }
    const bool hasMode = args.contains(QStringLiteral("mode")) && !args.value(QStringLiteral("mode")).toString().trimmed().isEmpty();
    const QString mode = hasMode
        ? args.value(QStringLiteral("mode")).toString().trimmed().toLower()
        : args.value(QStringLiteral("kind")).toString().trimmed().toLower();

    if (mode.isEmpty() || mode == QLatin1String("off") || mode == QLatin1String("none")) {
        m_core.m_player->cancelStopAfter();
        m_stopAfterModeLabel = QStringLiteral("off");
    } else if (mode == QLatin1String("current")) {
        m_core.m_player->armStopAfterCompletions(1);
        m_stopAfterModeLabel = QStringLiteral("current");
    } else if (mode == QLatin1String("count") || mode == QLatin1String("completions")) {
        const int value = args.contains(QStringLiteral("count"))
            ? args.value(QStringLiteral("count")).toInt(0)
            : args.value(QStringLiteral("value")).toInt(0);
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set requires a positive \"count\" or \"value\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterCompletions(value);
        m_stopAfterModeLabel = QStringLiteral("count");
    } else if (mode == QLatin1String("album")) {
        const QVector<Track> &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingInAlbum = 1;
        if (idx >= 0 && idx < queue.size()) {
            const Track &cur = queue.at(idx);
            remainingInAlbum = 1;
            for (int i = idx + 1; i < queue.size(); ++i) {
                const Track &next = queue.at(i);
                if (next.albumTitle == cur.albumTitle && next.albumArtistName == cur.albumArtistName) {
                    ++remainingInAlbum;
                } else {
                    break;
                }
            }
        }
        m_core.m_player->armStopAfterCompletions(remainingInAlbum);
        m_stopAfterModeLabel = QStringLiteral("album");
    } else if (mode == QLatin1String("end")) {
        const QVector<Track> &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingToEnd = 1;
        if (!queue.isEmpty()) {
            remainingToEnd = idx >= 0 && idx < queue.size()
                ? static_cast<int>(queue.size()) - idx
                : static_cast<int>(queue.size());
        }
        m_core.m_player->armStopAfterCompletions(std::max(1, remainingToEnd));
        m_stopAfterModeLabel = QStringLiteral("end");
    } else if (mode == QLatin1String("minutes")) {
        const int value = args.contains(QStringLiteral("minutes"))
            ? args.value(QStringLiteral("minutes")).toInt(0)
            : (args.contains(QStringLiteral("value"))
                   ? args.value(QStringLiteral("value")).toInt(0)
                   : args.value(QStringLiteral("count")).toInt(0));
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set minutes needs a positive \"value\" or \"minutes\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterMinutes(value);
        m_stopAfterModeLabel = QStringLiteral("minutes");
    } else {
        return makeError(QStringLiteral("stop-after-set \"mode\" must be off, current, count, album, end, or minutes"),
                         QStringLiteral("invalid-request"));
    }
    return stopAfterStatusJson();
}

QJsonObject RuntimeIpcV2::audioProfileJson(const QVector<AudioDeviceControl::DeviceState> &directDevices) const
{
    const PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();
    const bool exclusive = profile.mode == QLatin1String("bit-perfect");

    const QString sharedSink = profile.mode == QLatin1String("bit-perfect")
        ? (profile.sharedSink.isEmpty() ? QStringLiteral("auto") : profile.sharedSink)
        : (profile.sink.isEmpty() ? QStringLiteral("auto") : profile.sink);
    const QVector<OutputEndpoint> endpoints = m_core.m_playback != nullptr
        ? m_core.m_playback->sharedEndpoints(sharedSink)
        : QVector<OutputEndpoint>{};

    QJsonArray devicesArr;
    QSet<QString> seenIds;

    const bool defaultActive = !exclusive && profile.sharedEndpoint.isEmpty();
    devicesArr.append(QJsonObject{
        {QStringLiteral("id"), QStringLiteral("default")},
        {QStringLiteral("name"), QStringLiteral("System default")},
        {QStringLiteral("active"), defaultActive},
        {QStringLiteral("description"), QStringLiteral("Follow desktop audio session manager")},
        {QStringLiteral("kind"), QStringLiteral("shared")},
    });
    seenIds.insert(QStringLiteral("default"));

    for (const OutputEndpoint &ep : endpoints) {
        if (ep.name.isEmpty() || seenIds.contains(ep.name)) continue;
        seenIds.insert(ep.name);
        devicesArr.append(QJsonObject{
            {QStringLiteral("id"), ep.name},
            {QStringLiteral("name"), ep.label.isEmpty() ? ep.name : ep.label},
            {QStringLiteral("active"), !exclusive && profile.sharedEndpoint == ep.name},
            {QStringLiteral("description"), ep.name},
            {QStringLiteral("kind"), QStringLiteral("shared")},
        });
    }

    if (!directDevices.isEmpty()) {
        for (const AudioDeviceControl::DeviceState &dev : directDevices) {
            const QString id = !dev.stableId.isEmpty() ? dev.stableId : dev.hwPath;
            if (id.isEmpty() || seenIds.contains(id)) continue;
            seenIds.insert(id);
            const bool isActive = exclusive
                && ((!profile.deviceId.isEmpty() && profile.deviceId == dev.stableId)
                    || (!profile.device.isEmpty() && profile.device == dev.hwPath));
            const QString label = !dev.description.isEmpty() ? dev.description : dev.hwPath;
            QString desc = dev.hwPath;
            if (dev.heldByPipeWire()) {
                desc += QStringLiteral(" (held by PipeWire)");
            }
            devicesArr.append(QJsonObject{
                {QStringLiteral("id"), id},
                {QStringLiteral("hw_path"), dev.hwPath},
                {QStringLiteral("name"), label},
                {QStringLiteral("active"), isActive},
                {QStringLiteral("description"), desc},
                {QStringLiteral("kind"), QStringLiteral("direct")},
                {QStringLiteral("held_by_pipewire"), dev.heldByPipeWire()},
            });
        }
    } else {
        for (const auto &[name, hw] : enumerateAlsaCardsFallback()) {
            if (hw.isEmpty() || seenIds.contains(hw)) continue;
            seenIds.insert(hw);
            const bool isActive = exclusive && profile.device == hw;
            devicesArr.append(QJsonObject{
                {QStringLiteral("id"), hw},
                {QStringLiteral("hw_path"), hw},
                {QStringLiteral("name"), name.isEmpty() ? hw : name},
                {QStringLiteral("active"), isActive},
                {QStringLiteral("description"), QStringLiteral("ALSA direct (%1)").arg(hw)},
                {QStringLiteral("kind"), QStringLiteral("direct")},
            });
        }
    }

    QString activeDevice = QStringLiteral("default");
    if (exclusive) {
        if (!profile.deviceId.isEmpty()) activeDevice = profile.deviceId;
        else if (!profile.device.isEmpty()) activeDevice = profile.device;
    } else if (!profile.sharedEndpoint.isEmpty()) {
        activeDevice = profile.sharedEndpoint;
    }

    const int resampleRate = m_core.m_database != nullptr
        ? std::max(0, m_core.m_database->setting(QStringLiteral("playback.resampleRate"), QStringLiteral("0")).toInt())
        : 0;
    const int bufferMs = m_core.m_database != nullptr
        ? std::max(10, m_core.m_database->setting(QStringLiteral("playback.bufferMs"), QStringLiteral("200")).toInt())
        : 200;
    QString replayGainMode = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.replayGainMode")).trimmed().toLower()
        : QString{};
    if (replayGainMode.isEmpty()) {
        replayGainMode = profile.replayGain ? QStringLiteral("track") : QStringLiteral("off");
    }
    const double replayGainPreampDb = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.replayGainPreampDb"), QStringLiteral("0.0")).toDouble()
        : 0.0;
    const int crossfadeMs = m_core.m_database != nullptr
        ? std::max(0, m_core.m_database->setting(QStringLiteral("playback.crossfadeMs"), QStringLiteral("0")).toInt())
        : 0;
    const bool gapless = m_core.m_database == nullptr
        || m_core.m_database->setting(QStringLiteral("playback.gapless"), QStringLiteral("1")) != QLatin1String("0");
    QString dsdMode = m_core.m_database != nullptr
        ? m_core.m_database->setting(QStringLiteral("playback.dsdMode"), QStringLiteral("pcm")).trimmed().toLower()
        : QStringLiteral("pcm");
    if (dsdMode.isEmpty()) dsdMode = QStringLiteral("pcm");

    const OutputStatus outStatus = m_core.m_playback != nullptr ? m_core.m_playback->outputStatus() : OutputStatus{};
    const auto dsdCap = m_core.m_playback != nullptr ? m_core.m_playback->dsdSupport() : PlaybackBackend::DsdSupport{};
    const bool endpointsSupported = m_core.m_playback != nullptr && m_core.m_playback->supportsSharedEndpoint();
    const bool canReleaseDevice = m_core.m_output != nullptr && m_core.m_output->canReleaseOutputDevice();

    const auto namedEndpoint = [](const QString &label, const QString &name) {
        return label.isEmpty() ? name : label;
    };
    QStringList statusLines;
    if (outStatus.route == OutputStatus::Route::Direct) {
        statusLines << QStringLiteral("Playing directly to an ALSA device.");
    } else {
        QString tr = QStringLiteral("Using %1").arg(outStatus.transport.isEmpty()
                                                        ? QStringLiteral("no transport")
                                                        : outStatus.transport);
        if (!outStatus.transportNote.isEmpty()) {
            tr += QStringLiteral(" (%1)").arg(outStatus.transportNote);
        }
        statusLines << tr + QLatin1Char('.');
        const QString preferred = namedEndpoint(outStatus.preferredLabel, outStatus.preferredEndpoint);
        switch (outStatus.route) {
        case OutputStatus::Route::Waiting:
            statusLines << QStringLiteral("Waiting for %1 to return.").arg(preferred);
            break;
        case OutputStatus::Route::Fallback:
            statusLines << QStringLiteral("%1 is missing; playing through the system output.").arg(preferred);
            break;
        case OutputStatus::Route::Unsupported:
            statusLines << QStringLiteral("This transport cannot choose an output; the system decides.");
            break;
        default:
            break;
        }
        if (!outStatus.currentEndpoint.isEmpty()) {
            statusLines << QStringLiteral("Now playing to %1.").arg(namedEndpoint(outStatus.currentLabel, outStatus.currentEndpoint));
        }
    }

    return {
        {QStringLiteral("backend"), profile.backend},
        {QStringLiteral("mode"), profile.mode},
        {QStringLiteral("sink"), profile.sink},
        {QStringLiteral("shared_sink"), sharedSink},
        {QStringLiteral("shared_endpoint"), profile.sharedEndpoint},
        {QStringLiteral("shared_endpoint_label"), profile.sharedEndpointLabel},
        {QStringLiteral("shared_software_volume"), profile.sharedSoftwareVolume},
        {QStringLiteral("shared_allow_resample"), profile.sharedAllowResample},
        {QStringLiteral("shared_release_sink_on_pause"), profile.sharedReleaseSinkOnPause},
        {QStringLiteral("device"), profile.device},
        {QStringLiteral("device_id"), profile.deviceId},
        {QStringLiteral("device_label"), profile.deviceLabel},
        {QStringLiteral("devices"), devicesArr},
        {QStringLiteral("active_device"), activeDevice},
        {QStringLiteral("exclusive"), exclusive},
        {QStringLiteral("resample_rate"), resampleRate},
        {QStringLiteral("buffer_ms"), bufferMs},
        {QStringLiteral("replaygain_mode"), replayGainMode},
        {QStringLiteral("replaygain_preamp_db"), replayGainPreampDb},
        {QStringLiteral("crossfade_ms"), crossfadeMs},
        {QStringLiteral("gapless"), gapless},
        {QStringLiteral("dsd_mode"), dsdMode},
        {QStringLiteral("software_volume"), profile.softwareVolume},
        {QStringLiteral("allow_resample"), profile.allowResample},
        {QStringLiteral("release_sink_on_pause"), profile.releaseSinkOnPause},
        {QStringLiteral("read_ahead_mb"), profile.readAheadMb},
        {QStringLiteral("stream_buffer_mb"), profile.streamBufferMb},
        {QStringLiteral("auto_release_exclusive"), profile.autoReleaseExclusiveDevice},
        {QStringLiteral("auto_release_timeout_sec"), profile.autoReleaseTimeoutSec},
        {QStringLiteral("shared_endpoint_fallback"), profile.sharedEndpointFallback},
        {QStringLiteral("endpoints_supported"), endpointsSupported},
        {QStringLiteral("tooling_available"), AudioDeviceControl::toolingAvailable()},
        {QStringLiteral("can_release_output_device"), canReleaseDevice},
        {QStringLiteral("route"), outputRouteName(outStatus.route)},
        {QStringLiteral("output_transport"), outStatus.transport},
        {QStringLiteral("output_transport_note"), outStatus.transportNote},
        {QStringLiteral("output_preferred_endpoint"), outStatus.preferredEndpoint},
        {QStringLiteral("output_preferred_label"), outStatus.preferredLabel},
        {QStringLiteral("output_current_endpoint"), outStatus.currentEndpoint},
        {QStringLiteral("output_current_label"), outStatus.currentLabel},
        {QStringLiteral("output_status_text"), statusLines.join(QLatin1Char(' '))},
        {QStringLiteral("dsd_native_supported"), dsdCap.nativePassthrough},
        {QStringLiteral("dsd_pcm_supported"), dsdCap.pcmDecode},
    };
}

QJsonObject RuntimeIpcV2::handleAudioProfileStatus()
{
    if (!AudioDeviceControl::toolingAvailable()) {
        return audioProfileJson({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return audioProfileJson({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply](const AudioDeviceControl::Snapshot &snap) mutable {
        if (*sharedReply) {
            (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap)));
        }
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioProfileSet(const QJsonObject &args)
{
    PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();

    bool exclusive = profile.mode == QLatin1String("bit-perfect");
    if (args.contains(QStringLiteral("exclusive"))) {
        exclusive = args.value(QStringLiteral("exclusive")).toBool(exclusive);
    } else if (args.contains(QStringLiteral("mode"))) {
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (mode == QLatin1String("bit-perfect") || mode == QLatin1String("exclusive")) {
            exclusive = true;
        } else if (mode == QLatin1String("shared")) {
            exclusive = false;
        } else {
            return makeError(QStringLiteral("audio-profile-set \"mode\" must be shared or bit-perfect"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (args.contains(QStringLiteral("shared_sink")) || args.contains(QStringLiteral("sink"))) {
        const QString sink = (args.contains(QStringLiteral("shared_sink"))
            ? args.value(QStringLiteral("shared_sink"))
            : args.value(QStringLiteral("sink"))).toString().trimmed().toLower();
        if (!sink.isEmpty()) {
            profile.sharedSink = sink;
            if (!exclusive) profile.sink = sink;
        }
    }
    if (args.contains(QStringLiteral("shared_software_volume")) || args.contains(QStringLiteral("software_volume"))) {
        const bool swVol = (args.contains(QStringLiteral("shared_software_volume"))
            ? args.value(QStringLiteral("shared_software_volume"))
            : args.value(QStringLiteral("software_volume"))).toBool(true);
        profile.sharedSoftwareVolume = swVol;
        if (!exclusive) profile.softwareVolume = swVol;
    }
    if (args.contains(QStringLiteral("shared_allow_resample")) || args.contains(QStringLiteral("allow_resample"))) {
        const bool allowRes = (args.contains(QStringLiteral("shared_allow_resample"))
            ? args.value(QStringLiteral("shared_allow_resample"))
            : args.value(QStringLiteral("allow_resample"))).toBool(false);
        profile.sharedAllowResample = allowRes;
        if (!exclusive) profile.allowResample = allowRes;
    }
    if (args.contains(QStringLiteral("shared_release_sink_on_pause")) || args.contains(QStringLiteral("release_sink_on_pause"))) {
        const bool rel = (args.contains(QStringLiteral("shared_release_sink_on_pause"))
            ? args.value(QStringLiteral("shared_release_sink_on_pause"))
            : args.value(QStringLiteral("release_sink_on_pause"))).toBool(true);
        profile.sharedReleaseSinkOnPause = rel;
        if (!exclusive) profile.releaseSinkOnPause = rel;
    }
    if (args.contains(QStringLiteral("read_ahead_mb"))) {
        profile.readAheadMb = std::clamp(args.value(QStringLiteral("read_ahead_mb")).toInt(profile.readAheadMb), 0, 1024);
    }
    if (args.contains(QStringLiteral("stream_buffer_mb"))) {
        profile.streamBufferMb = std::clamp(args.value(QStringLiteral("stream_buffer_mb")).toInt(profile.streamBufferMb), 4, 512);
    }
    if (args.contains(QStringLiteral("auto_release_exclusive"))) {
        profile.autoReleaseExclusiveDevice = args.value(QStringLiteral("auto_release_exclusive")).toBool(false);
    }
    if (args.contains(QStringLiteral("auto_release_timeout_sec"))) {
        profile.autoReleaseTimeoutSec = std::clamp(args.value(QStringLiteral("auto_release_timeout_sec")).toInt(15), 1, 600);
    }
    if (args.contains(QStringLiteral("shared_endpoint_fallback"))) {
        profile.sharedEndpointFallback = args.value(QStringLiteral("shared_endpoint_fallback")).toBool(false);
    }
    if (args.contains(QStringLiteral("shared_endpoint"))) {
        const QString ep = args.value(QStringLiteral("shared_endpoint")).toString().trimmed();
        if (ep.isEmpty() || ep == QLatin1String("default")) {
            profile.sharedEndpoint.clear();
            profile.sharedEndpointLabel.clear();
        } else {
            profile.sharedEndpoint = ep;
            profile.sharedEndpointLabel = ep;
            if (m_core.m_playback != nullptr) {
                const QString qsink = profile.sharedSink.isEmpty() ? QStringLiteral("auto") : profile.sharedSink;
                for (const OutputEndpoint &oep : m_core.m_playback->sharedEndpoints(qsink)) {
                    if (oep.name == ep && !oep.label.isEmpty()) {
                        profile.sharedEndpointLabel = oep.label;
                        break;
                    }
                }
            }
        }
    }

    if (args.contains(QStringLiteral("resample_rate"))) {
        const int rate = args.value(QStringLiteral("resample_rate")).toInt(-1);
        if (rate < 0 || rate > 768000) {
            return makeError(QStringLiteral("audio-profile-set \"resample_rate\" must be between 0 and 768000"),
                             QStringLiteral("invalid-request"));
        }
        profile.sharedAllowResample = rate > 0;
        if (!exclusive) profile.allowResample = rate > 0;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.resampleRate"), QString::number(rate));
        }
    }
    if (args.contains(QStringLiteral("buffer_ms"))) {
        const int bufferMs = args.value(QStringLiteral("buffer_ms")).toInt(0);
        if (bufferMs < 10 || bufferMs > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"buffer_ms\" must be between 10 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.bufferMs"), QString::number(bufferMs));
        }
    }
    if (args.contains(QStringLiteral("replaygain_mode"))) {
        const QString rg = args.value(QStringLiteral("replaygain_mode")).toString().trimmed().toLower();
        if (rg != QLatin1String("off") && rg != QLatin1String("track")
            && rg != QLatin1String("album") && rg != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_mode\" must be off, track, album, or auto"),
                             QStringLiteral("invalid-request"));
        }
        profile.replayGain = (rg != QLatin1String("off"));
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.replayGainMode"), rg);
        }
    }
    if (args.contains(QStringLiteral("replaygain_preamp_db"))) {
        const double preamp = args.value(QStringLiteral("replaygain_preamp_db")).toDouble(0.0);
        if (!std::isfinite(preamp) || preamp < -24.0 || preamp > 24.0) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_preamp_db\" must be between -24 and 24"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.replayGainPreampDb"), QString::number(preamp, 'f', 2));
        }
    }
    if (args.contains(QStringLiteral("crossfade_ms"))) {
        const int xfade = args.value(QStringLiteral("crossfade_ms")).toInt(-1);
        if (xfade < 0 || xfade > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"crossfade_ms\" must be between 0 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.crossfadeMs"), QString::number(xfade));
        }
    }
    if (args.contains(QStringLiteral("gapless"))) {
        const bool gapless = args.value(QStringLiteral("gapless")).toBool(true);
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.gapless"), gapless ? QStringLiteral("1") : QStringLiteral("0"));
        }
    }
    if (args.contains(QStringLiteral("dsd_mode"))) {
        const QString dsd = args.value(QStringLiteral("dsd_mode")).toString().trimmed().toLower();
        if (dsd != QLatin1String("pcm") && dsd != QLatin1String("native")
            && dsd != QLatin1String("dop") && dsd != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"dsd_mode\" must be pcm, native, dop, or auto"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("playback.dsdMode"), dsd);
        }
    }

    const QString requestedDevice = args.contains(QStringLiteral("device"))
        ? args.value(QStringLiteral("device")).toString().trimmed()
        : (args.contains(QStringLiteral("active_device"))
               ? args.value(QStringLiteral("active_device")).toString().trimmed()
               : QString{});
    const QString requestedDirectDevice = args.contains(QStringLiteral("direct_device"))
        ? args.value(QStringLiteral("direct_device")).toString().trimmed()
        : QString{};

    auto applyAndRespond = [this, profile, exclusive, requestedDevice, requestedDirectDevice](
                               const QVector<AudioDeviceControl::DeviceState> &directDevices) mutable -> QJsonObject {
        const QString directTarget = !requestedDirectDevice.isEmpty()
            ? requestedDirectDevice
            : (exclusive ? requestedDevice : QString{});
        if (!directTarget.isEmpty() && directTarget != QLatin1String("default")) {
            bool matched = false;
            for (const AudioDeviceControl::DeviceState &dev : directDevices) {
                if ((!dev.stableId.isEmpty() && dev.stableId == directTarget)
                    || dev.hwPath == directTarget) {
                    profile.deviceId = dev.stableId;
                    profile.device = dev.hwPath;
                    profile.deviceLabel = dev.description;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                profile.device = directTarget;
                profile.deviceId = directTarget.startsWith(QLatin1String("hw:")) ? QString{} : directTarget;
                profile.deviceLabel = directTarget;
            }
        }
        if (exclusive) {
            profile.mode = QStringLiteral("bit-perfect");
            profile.sink = QStringLiteral("alsa");
            profile.softwareVolume = false;
            profile.allowResample = false;
            profile.releaseSinkOnPause = true;
        } else {
            profile = profile.toSharedMode();
            if (requestedDevice == QLatin1String("default")) {
                profile.sharedEndpoint.clear();
                profile.sharedEndpointLabel.clear();
            } else if (!requestedDevice.isEmpty()) {
                profile.sharedEndpoint = requestedDevice;
                profile.sharedEndpointLabel = requestedDevice;
                if (m_core.m_playback != nullptr) {
                    for (const OutputEndpoint &ep : m_core.m_playback->sharedEndpoints(profile.sink)) {
                        if (ep.name == requestedDevice && !ep.label.isEmpty()) {
                            profile.sharedEndpointLabel = ep.label;
                            break;
                        }
                    }
                }
            }
        }

        if (m_core.m_output != nullptr) {
            m_core.m_output->applyProfile(profile);
        } else {
            m_core.setActivePlaybackProfile(profile);
            m_core.saveActivePlaybackProfile(profile);
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           {{QStringLiteral("status"), m_core.ipcStatus()}});
        return audioProfileJson(directDevices);
    };

    if (!AudioDeviceControl::toolingAvailable()) {
        return applyAndRespond({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return applyAndRespond({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(
        ctx->token(), [ctx, sharedReply, applyAndRespond = std::move(applyAndRespond)](
                 const AudioDeviceControl::Snapshot &snap) mutable {
            const QJsonObject out = applyAndRespond(AudioDeviceControl::enumerate(snap));
            if (*sharedReply) (*sharedReply)(out);
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioDeviceTakeover(const QJsonObject &args)
{
    const QString target = args.value(QStringLiteral("device")).toString().trimmed();
    if (target.isEmpty()) {
        return makeError(QStringLiteral("audio-device-takeover requires a \"device\" id or hw path"),
                         QStringLiteral("invalid-request"));
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError(QStringLiteral("PipeWire device takeover tooling is unavailable."),
                         QStringLiteral("unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Audio device takeover cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const auto dev = AudioDeviceControl::findSelected(snap, target, target);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        QString err;
        if (!AudioDeviceControl::takeOver(*dev, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Could not take over audio device.") : err, QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           {{QStringLiteral("status"), m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap2)));
        });
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleAudioDeviceRelease(const QJsonObject &args)
{
    const QString target = args.value(QStringLiteral("device")).toString().trimmed();
    if (target.isEmpty()) {
        if (m_core.m_output != nullptr) {
            m_core.m_output->releaseHeldOutputDevice();
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           {{QStringLiteral("status"), m_core.ipcStatus()}});
        return handleAudioProfileStatus();
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError(QStringLiteral("PipeWire device release tooling is unavailable."),
                         QStringLiteral("unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Audio device release cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const auto dev = AudioDeviceControl::findSelected(snap, target, target);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        QString err;
        if (!AudioDeviceControl::release(*dev, -1, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.isEmpty() ? QStringLiteral("Could not release audio device.") : err, QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           {{QStringLiteral("status"), m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) (*sharedReply)(audioProfileJson(AudioDeviceControl::enumerate(snap2)));
        });
    });
    return {};
}

QJsonObject RuntimeIpcV2::handlePlaybackResumeStatus()
{
    QJsonObject saved;
    if (m_core.m_state != nullptr) {
        saved = QJsonDocument::fromJson(m_core.m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    }
    const int queueIndex = saved.value(QStringLiteral("queueIndex")).toInt(-1);
    const QString trackPath = saved.value(QStringLiteral("trackPath")).toString();
    const QString state = saved.value(QStringLiteral("state")).toString();
    const qint64 positionMs = saved.value(QStringLiteral("positionMs")).isString()
        ? saved.value(QStringLiteral("positionMs")).toString().toLongLong()
        : saved.value(QStringLiteral("positionMs")).toInteger(0);
    const qint64 savedAt = saved.value(QStringLiteral("savedAt")).toInteger(0);
    const bool available = !trackPath.isEmpty()
        && (state == QLatin1String("playing") || state == QLatin1String("paused"));

    Track resolved;
    if (!trackPath.isEmpty()) {
        if (m_core.m_player != nullptr) {
            const QVector<Track> &q = m_core.m_player->queue();
            if (queueIndex >= 0 && queueIndex < q.size() && q.at(queueIndex).path == trackPath) {
                resolved = q.at(queueIndex);
            } else {
                for (const Track &t : q) {
                    if (t.path == trackPath) {
                        resolved = t;
                        break;
                    }
                }
            }
        }
        if (resolved.path.isEmpty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(trackPath);
        }
        if (resolved.path.isEmpty()) {
            resolved.path = trackPath;
            resolved.filename = fileNameQ(trackPath);
            resolved.title = completeBaseNameQ(trackPath);
        }
    }

    const QString titleDisplay = resolved.title.isEmpty() && !resolved.path.isEmpty()
        ? resolved.filename
        : resolved.title;
    return {
        {QStringLiteral("available"), available},
        {QStringLiteral("path"), TrackJson::publicPath(trackPath)},
        {QStringLiteral("title"), titleDisplay},
        {QStringLiteral("artist"), resolved.artistName},
        {QStringLiteral("album"), resolved.albumTitle},
        {QStringLiteral("position_sec"), static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {QStringLiteral("duration_sec"), static_cast<double>(std::max<qint64>(0, resolved.durationMs)) / 1000.0},
        {QStringLiteral("position_ms"), std::max<qint64>(0, positionMs)},
        {QStringLiteral("duration_ms"), std::max<qint64>(0, resolved.durationMs)},
        {QStringLiteral("queue_index"), queueIndex},
        {QStringLiteral("state"), state},
        {QStringLiteral("saved_at"), savedAt},
        {QStringLiteral("save_position"), m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->savePositionEnabled()},
        {QStringLiteral("restore_state"), m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->restoreStateEnabled()},
        {QStringLiteral("saved_queue_unlimited"), m_core.m_queueSession && m_core.m_queueSession->savedQueueUnlimitedSetting()},
        {QStringLiteral("radio_saved_queue_unlimited"), m_core.m_queueSession && m_core.m_queueSession->radioSavedQueueUnlimitedSetting()},
        {QStringLiteral("saved_queue_limit"), m_core.m_state ? m_core.m_state->setting(
            QStringLiteral("queue.savedQueueLimit"), QStringLiteral("15")).toInt() : 15},
        {QStringLiteral("radio_saved_queue_limit"), m_core.m_state ? m_core.m_state->setting(
            QStringLiteral("queue.radioSavedQueueLimit"), QStringLiteral("15")).toInt() : 15},
    };
}

QJsonObject RuntimeIpcV2::handlePlaybackResumeApply(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();
    if (action != QLatin1String("resume") && action != QLatin1String("dismiss") && action != QLatin1String("settings")) {
        return makeError(QStringLiteral("playback-resume-apply requires \"action\" of resume, dismiss, or settings"),
                         QStringLiteral("invalid-request"));
    }

    const auto applyLimit = [&](const QString &key, const QJsonObject &current) {
        return args.value(key).toInt(current.value(key).toInt());
    };
    const auto regularLimit = QStringLiteral("saved_queue_limit");
    const auto radioLimit = QStringLiteral("radio_saved_queue_limit");
    const auto regularUnlimited = QStringLiteral("saved_queue_unlimited");
    const auto radioUnlimited = QStringLiteral("radio_saved_queue_unlimited");
    const bool changesLimits = args.contains(regularLimit) || args.contains(radioLimit)
        || args.contains(regularUnlimited) || args.contains(radioUnlimited);
    if (changesLimits) {
        for (const auto &key : {regularLimit, radioLimit}) {
            if (args.contains(key) && (args.value(key).toInt(-1) < 1 || args.value(key).toInt(-1) > 10000)) {
                return makeError(QStringLiteral("Queue snapshot limits must be integers from 1 to 10000"),
                                 QStringLiteral("invalid-request"));
            }
        }
        for (const auto &key : {regularUnlimited, radioUnlimited}) {
            if (args.contains(key) && !args.value(key).isBool()) {
                return makeError(QStringLiteral("Unlimited queue snapshot flags must be booleans"),
                                 QStringLiteral("invalid-request"));
            }
        }
        if (action != QLatin1String("settings") || !m_core.m_queueSession) {
            return makeError(QStringLiteral("Queue snapshot limits require the settings action"),
                             QStringLiteral("invalid-request"));
        }
        const auto current = handlePlaybackResumeStatus();
        m_core.m_queueSession->applySavedQueueLimits(
            args.value(regularUnlimited).toBool(current.value(regularUnlimited).toBool()),
            args.value(radioUnlimited).toBool(current.value(radioUnlimited).toBool()),
            applyLimit(regularLimit, current), applyLimit(radioLimit, current));
    }
    if (m_core.m_playbackStateKeeper != nullptr
        && (args.contains(QStringLiteral("save_position")) || args.contains(QStringLiteral("restore_state")))) {
        const bool savePos = args.contains(QStringLiteral("save_position"))
            ? args.value(QStringLiteral("save_position")).toBool(m_core.m_playbackStateKeeper->savePositionEnabled())
            : m_core.m_playbackStateKeeper->savePositionEnabled();
        const bool restoreState = args.contains(QStringLiteral("restore_state"))
            ? args.value(QStringLiteral("restore_state")).toBool(m_core.m_playbackStateKeeper->restoreStateEnabled())
            : m_core.m_playbackStateKeeper->restoreStateEnabled();
        m_core.m_playbackStateKeeper->setResumeSettings(savePos, restoreState);
    }

    if (action == QLatin1String("settings")) {
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        QJsonObject out = handlePlaybackResumeStatus();
        out.insert(QStringLiteral("action"), QStringLiteral("settings"));
        out.insert(QStringLiteral("message"), QStringLiteral("Playback resume settings saved."));
        return out;
    }

    if (action == QLatin1String("dismiss")) {
        if (m_core.m_playbackStateKeeper != nullptr) {
            m_core.m_playbackStateKeeper->invalidateResume();
        }
        if (m_core.m_state != nullptr) {
            m_core.m_state->removeSetting(QStringLiteral("playback.state"));
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        return {
            {QStringLiteral("action"), QStringLiteral("dismiss")},
            {QStringLiteral("available"), false},
        };
    }

    // action == "resume"
    QJsonObject saved;
    if (m_core.m_state != nullptr) {
        saved = QJsonDocument::fromJson(m_core.m_state->setting(QStringLiteral("playback.state")).toUtf8()).object();
    }
    const QString trackPath = saved.value(QStringLiteral("trackPath")).toString();
    const QString state = saved.value(QStringLiteral("state")).toString();
    const int savedIdx = saved.value(QStringLiteral("queueIndex")).toInt(-1);
    const qint64 positionMs = saved.value(QStringLiteral("positionMs")).isString()
        ? saved.value(QStringLiteral("positionMs")).toString().toLongLong()
        : saved.value(QStringLiteral("positionMs")).toInteger(0);
    if (trackPath.isEmpty() || (state != QLatin1String("playing") && state != QLatin1String("paused"))) {
        return makeError(QStringLiteral("No saved playback state is available to resume"), QStringLiteral("unavailable"));
    }
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }

    int targetIdx = -1;
    const QVector<Track> &q = m_core.m_player->queue();
    if (savedIdx >= 0 && savedIdx < q.size() && q.at(savedIdx).path == trackPath) {
        targetIdx = savedIdx;
    } else {
        for (int i = 0; i < q.size(); ++i) {
            if (q.at(i).path == trackPath) {
                targetIdx = i;
                break;
            }
        }
    }
    if (targetIdx < 0) {
        Track track = m_core.m_database != nullptr ? m_core.m_database->trackForPath(trackPath) : Track{};
        if (track.path.isEmpty() && pathExistsQ(trackPath)) {
            track.path = trackPath;
            track.filename = fileNameQ(trackPath);
            track.title = completeBaseNameQ(trackPath);
        }
        if (track.path.isEmpty()) {
            return makeError(QStringLiteral("Saved track is no longer available"), QStringLiteral("not-found"));
        }
        m_core.m_player->appendTracks({track});
        targetIdx = static_cast<int>(m_core.m_player->queue().size()) - 1;
    }

    const bool playing = state == QLatin1String("playing")
        && !m_core.m_player->queue().at(targetIdx).hasServiceSource();
    if (m_core.m_playbackStateKeeper != nullptr) {
        m_core.m_playbackStateKeeper->resumeAt(targetIdx, std::max<qint64>(0, positionMs), playing, 0);
    } else {
        m_core.m_player->playAt(targetIdx, false, !playing);
        if (positionMs > 0) m_core.m_player->seekTo(positionMs);
    }
    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
    return {
        {QStringLiteral("action"), QStringLiteral("resume")},
        {QStringLiteral("resumed"), true},
        {QStringLiteral("path"), TrackJson::publicPath(trackPath)},
        {QStringLiteral("position_sec"), static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleShufflePercent(const QJsonObject &args)
{
    if (!args.contains(QStringLiteral("library_percent")) && !args.contains(QStringLiteral("radio_percent"))) {
        return makeError(QStringLiteral("shuffle-percent needs \"library_percent\" and/or \"radio_percent\""),
                         QStringLiteral("invalid-request"));
    }
    if (args.contains(QStringLiteral("library_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("library_percent")).toInt(20), 0, 100);
        m_core.m_player->setLibraryShufflePercent(pct);
    }
    if (args.contains(QStringLiteral("radio_percent"))) {
        const int pct = std::clamp(args.value(QStringLiteral("radio_percent")).toInt(80), 0, 100);
        m_core.m_player->setRadioShufflePercent(pct);
    }
    return {
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("library_shuffle_percent"), m_core.m_player->libraryShufflePercent()},
        {QStringLiteral("radio_shuffle_percent"), m_core.m_player->radioShufflePercent()},
    };
}

// ============================================================================
// 5. Playlists & Auto-saved Queue Snapshots
// ============================================================================


QJsonObject RuntimeIpcV2::handleQueueSnapshotsList()
{
    const QJsonObject root = m_core.m_queueSession ? m_core.m_queueSession->loadQueueSnapshotsRoot() : QJsonObject{};
    QJsonArray savedArr;
    QJsonArray backlogArr;
    QJsonArray radioArr;
    QJsonArray allArr;
    QSet<QString> seenAutoIds;
    int ordinal = 1;

    const auto appendEntry = [&](const QJsonObject &snap, const QString &kind, QJsonArray &bucket, bool dedupeById) {
        if (snap.isEmpty()) return;
        const QString id = snap.value(QStringLiteral("id")).toString();
        if (dedupeById && !id.isEmpty()) {
            if (seenAutoIds.contains(id)) return;
            seenAutoIds.insert(id);
        }
        const QJsonObject entry = normalizeSnapshotEntry(snap, kind, ordinal++);
        bucket.append(entry);
        allArr.append(entry);
    };

    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("saved"), savedArr, /*dedupeById=*/false);
    }
    const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
    if (!previous.isEmpty()) {
        const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
        const QJsonObject obj = v.toObject();
        const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
        appendEntry(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("regular"), backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio_backlog"), radioArr, /*dedupeById=*/true);
    }
    for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
        appendEntry(v.toObject(), QStringLiteral("radio"), radioArr, /*dedupeById=*/true);
    }
    return {
        {QStringLiteral("saved"), savedArr},
        {QStringLiteral("backlog"), backlogArr},
        {QStringLiteral("radio_backlog"), radioArr},
        {QStringLiteral("snapshots"), allArr},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotTracks(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-tracks requires \"key\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultSnapshotLimit, 0, kMaxCollectionLimit);

    const QJsonObject root = m_core.m_queueSession->loadQueueSnapshotsRoot();
    QJsonObject found;
    QString foundKind;
    int foundOrdinal = 1;
    int ordinal = 1;

    const auto matchesKey = [&key](const QJsonObject &snap) {
        if (snap.isEmpty()) return false;
        return snap.value(QStringLiteral("key")).toString() == key
            || snap.value(QStringLiteral("id")).toString() == key
            || compositeSnapshotKey(snap) == key;
    };
    const auto inspect = [&](const QJsonObject &snap, const QString &kind) -> bool {
        if (snap.isEmpty()) return false;
        const int curOrd = ordinal++;
        if (matchesKey(snap)) {
            found = snap;
            foundKind = kind;
            foundOrdinal = curOrd;
            return true;
        }
        return false;
    };

    bool matched = false;
    for (const auto &v : root.value(QStringLiteral("saved")).toArray()) {
        if (inspect(v.toObject(), QStringLiteral("saved"))) { matched = true; break; }
    }
    if (!matched) {
        const QJsonObject previous = root.value(QStringLiteral("previous")).toObject();
        if (!previous.isEmpty()) {
            const bool isRadio = previous.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            matched = inspect(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"));
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("backlog")).toArray()) {
            const QJsonObject obj = v.toObject();
            const bool isRadio = obj.value(QStringLiteral("source")).toString().trimmed() == QLatin1String("radio");
            if (inspect(obj, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"))) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("regular")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("regular"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radioBacklog")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio_backlog"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : root.value(QStringLiteral("radio")).toArray()) {
            if (inspect(v.toObject(), QStringLiteral("radio"))) { matched = true; break; }
        }
    }
    if (!matched) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }

    const QJsonObject normalized = normalizeSnapshotEntry(found, foundKind, foundOrdinal);
    const QJsonArray rawTracks = found.value(QStringLiteral("tracks")).toArray();
    const int total = static_cast<int>(rawTracks.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);

    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(end - start));
    bool hasExtensionTracks = false;
    for (int i = start; i < end; ++i) {
        const QJsonObject obj = rawTracks.at(i).toObject();
        Track track = QueueSession::snapshotTrackFromJson(obj);
        if (track.durationMs <= 0 && obj.value(QStringLiteral("durationMs")).isDouble()) {
            track.durationMs = obj.value(QStringLiteral("durationMs")).toInteger(0);
        }
        if (track.hasServiceSource() || isExtensionMedia(track.path)) {
            hasExtensionTracks = true;
        }
        tracks.push_back(std::move(track));
    }
    if (hasExtensionTracks) {
        m_core.hydrateExtensionTracks(tracks);
    }

    const int current = normalized.value(QStringLiteral("current_index")).toInt(-1);
    const int playNextEnd = std::clamp(found.value(QStringLiteral("playNextInsertIndex")).toInt(-1), -1, total);
    QJsonArray tracksOut;
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const auto &track = tracks.at(i);
        auto json = serializeTrack(track, start + i);
        addQueueTrackIndicators(json, track, start + i, current, playNextEnd);
        tracksOut.append(std::move(json));
    }
    return {
        {QStringLiteral("key"), normalized.value(QStringLiteral("key")).toString()},
        {QStringLiteral("name"), normalized.value(QStringLiteral("name")).toString()},
        {QStringLiteral("kind"), normalized.value(QStringLiteral("kind")).toString()},
        {QStringLiteral("saved_at"), normalized.value(QStringLiteral("saved_at"))},
        {QStringLiteral("current_index"), current},
        {QStringLiteral("play_next_insert_index"), playNextEnd},
        {QStringLiteral("total_count"), total},
        {QStringLiteral("offset"), start},
        {QStringLiteral("limit"), limit},
        {QStringLiteral("has_more"), end < total},
        {QStringLiteral("tracks"), tracksOut},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotRestore(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString key = args.value(QStringLiteral("key")).toString();
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-restore requires \"key\""), QStringLiteral("invalid-request"));
    }
    const QJsonObject snap = m_core.m_queueSession->queueSnapshotByKey(key);
    if (snap.isEmpty()) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }
    const int playIndex = args.value(QStringLiteral("play_index")).toInt(0);
    m_core.m_queueSession->restoreSnapshot(snap, key, playIndex);
    return {
        {QStringLiteral("restored"), true},
        {QStringLiteral("key"), key},
        {QStringLiteral("status"), m_core.ipcStatus()},
        {QStringLiteral("revision"), static_cast<qint64>(m_core.m_player->queueRevision())},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotSaveAs(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-save-as requires a non-empty \"name\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_player == nullptr || m_core.m_player->queue().isEmpty()) {
        return makeError(QStringLiteral("Queue is empty"), QStringLiteral("empty-queue"));
    }
    m_core.m_queueSession->saveCurrentQueueAs(name);
    return {
        {QStringLiteral("saved"), true},
        {QStringLiteral("name"), name},
    };
}

QJsonObject RuntimeIpcV2::handleQueueSnapshotsRemove(const QJsonObject &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    QStringList keys;
    for (const auto &v : args.value(QStringLiteral("keys")).toArray()) {
        if (v.isString() && !v.toString().isEmpty()) keys.append(v.toString());
    }
    if (keys.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshots-remove requires a non-empty \"keys\" array"),
                         QStringLiteral("invalid-request"));
    }
    const int removed = m_core.m_queueSession->removeSnapshots(keys);
    return {{QStringLiteral("removed"), removed}};
}

// ============================================================================
// 6. Files
// ============================================================================


QJsonObject RuntimeIpcV2::handleRateAlbum(const QJsonObject &args)
{
    const QString albumArtist = args.value(QStringLiteral("album_artist")).toString();
    const QString albumTitle = args.value(QStringLiteral("album_title")).toString();
    const QString releaseId = args.value(QStringLiteral("release")).toString();
    const bool clear = args.value(QStringLiteral("clear")).toBool(false);
    int rating = -1;
    if (!clear) {
        rating = args.contains(QStringLiteral("rating"))
            ? args.value(QStringLiteral("rating")).toInt(-1)
            : args.value(QStringLiteral("rating0To100")).toInt(-1);
        if (rating < 0 || rating > 100) {
            return makeError(QStringLiteral("rate-album needs a rating in 0..100 or \"clear\": true"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (m_core.m_selectedHistory && m_core.m_ratingSyncService != nullptr) {
        if (releaseId.isEmpty() && (albumArtist.isEmpty() || albumTitle.isEmpty())) {
            return makeError(QStringLiteral("rate-album requires \"release\" or \"album_artist\" and \"album_title\""),
                             QStringLiteral("invalid-request"));
        }
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
            return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
        }
        auto submitRelease = [this, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](const QString &subject) mutable {
            if (subject.isEmpty()) {
                reply(makeError(QStringLiteral("No Core release found for this album"), QStringLiteral("not-found")));
                return;
            }
            m_core.m_ratingSyncService->editPersonalAnnotation(
                subject, {}, rating, std::nullopt,
                [this, subject, albumArtist, albumTitle, rating, clear, reply = std::move(reply)](QString editId, QString error) mutable {
                    if (!error.isEmpty()) {
                        reply(makeError(error));
                        return;
                    }
                    ++m_libraryRevision;
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
                    reply({
                        {QStringLiteral("release"), subject},
                        {QStringLiteral("album_artist"), albumArtist},
                        {QStringLiteral("album_title"), albumTitle},
                        {QStringLiteral("rating"), clear ? Rating::unset : rating},
                        {QStringLiteral("cleared"), clear},
                        {QStringLiteral("edit_id"), editId},
                    });
                });
        };
        if (!releaseId.isEmpty()) {
            submitRelease(releaseId);
            return {};
        }
        LibraryReader::CatalogueQuery q;
        q.page = LibraryReader::CatalogueQuery::Page::Albums;
        q.artist = albumArtist;
        q.showPlaceholders = false;
        auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
        ensureLibraryReader()->localCatalogue(
            ctx->token(), 1, std::move(q),
            [ctx, albumTitle, submitRelease = std::move(submitRelease)](Async::Result<LibraryReader::CatalogueRows> res) mutable {
                QString matchedRelease;
                if (res.ok() && res.value) {
                    for (const Album &a : res.value->albums) {
                        if (a.title == albumTitle && a.browseId.startsWith(QLatin1String("release_"))) {
                            matchedRelease = a.browseId;
                            break;
                        }
                    }
                }
                submitRelease(matchedRelease);
            });
        return {};
    }

    if (albumArtist.isEmpty() || albumTitle.isEmpty()) {
        return makeError(QStringLiteral("rate-album requires \"album_artist\" and \"album_title\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) return makeError(QStringLiteral("Library database is unavailable"));
    const bool ok = clear
        ? m_core.m_database->clearUserAlbumRating(albumArtist, albumTitle)
        : m_core.m_database->setUserAlbumRating(albumArtist, albumTitle, rating);
    if (!ok) {
        return makeError(QStringLiteral("rate-album failed: %1").arg(m_core.m_database->lastError()));
    }
    ++m_libraryRevision;
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
    return {
        {QStringLiteral("album_artist"), albumArtist},
        {QStringLiteral("album_title"), albumTitle},
        {QStringLiteral("rating"), clear ? Rating::unset : rating},
        {QStringLiteral("cleared"), clear},
    };
}

QJsonObject RuntimeIpcV2::handleTrackFlagsGet(const QJsonObject &args)
{
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return {{QStringLiteral("flags"), QJsonObject{}}};
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto sources = m_core.radioSources();
    QVector<Track> tracks;
    QStringList requestedPaths;
    tracks.reserve(pathsArr.size());
    requestedPaths.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        requestedPaths.push_back(p);
        Track t = m_core.ipcPathTrack(sources, p);
        if (t.path.isEmpty()) t.path = p;
        tracks.push_back(std::move(t));
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->trackFlags(
        ctx->token(), 1, std::move(tracks),
        [ctx, requestedPaths = std::move(requestedPaths), reply = std::move(reply)](
            Async::Result<LibraryReader::TrackFlagBatch> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.isEmpty() ? QStringLiteral("Track flags lookup failed") : res.error.message));
                return;
            }
            QJsonObject flagsObj;
            for (const QString &p : requestedPaths) {
                const auto f = res.value->value(p);
                flagsObj.insert(p, QJsonObject{
                    {QStringLiteral("never_radio"), f.neverRadio},
                    {QStringLiteral("no_learn"), f.noLearn},
                });
            }
            reply({{QStringLiteral("flags"), flagsObj}});
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleTrackFlagsSet(const QJsonObject &args)
{
    const QString flag = args.value(QStringLiteral("flag")).toString().trimmed();
    if (flag != QLatin1String("never_radio") && flag != QLatin1String("no_learn")) {
        return makeError(QStringLiteral("track-flags-set \"flag\" must be never_radio or no_learn"),
                         QStringLiteral("invalid-request"));
    }
    if (!args.value(QStringLiteral("on")).isBool()) {
        return makeError(QStringLiteral("track-flags-set needs boolean \"on\""), QStringLiteral("invalid-request"));
    }
    const bool on = args.value(QStringLiteral("on")).toBool();
    const QJsonArray pathsArr = args.value(QStringLiteral("paths")).toArray();
    if (pathsArr.isEmpty()) {
        return makeError(QStringLiteral("track-flags-set requires a non-empty \"paths\" array"),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    QVector<AppCore::TrackFlagEdit> edits;
    edits.reserve(pathsArr.size());
    for (const auto &v : pathsArr) {
        const QString p = v.toString();
        if (p.isEmpty()) continue;
        AppCore::TrackFlagEdit edit;
        edit.path = p;
        edit.on = on;
        edits.push_back(std::move(edit));
    }

    m_core.setTrackFlagsForSongsAsync(
        flag, edits,
        [this, flag, on, reply = std::move(reply)](QVector<AppCore::TrackFlagEditResult> results) mutable {
            QJsonArray arr;
            for (const auto &r : results) {
                arr.append(QJsonObject{
                    {QStringLiteral("path"), r.path},
                    {QStringLiteral("ok"), r.ok},
                    {QStringLiteral("changed_paths"), QJsonArray::fromStringList(r.changedPaths)},
                });
            }
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("track_flags")});
            reply({
                {QStringLiteral("flag"), flag},
                {QStringLiteral("on"), on},
                {QStringLiteral("results"), arr},
            });
        });
    return {};
}

// ============================================================================
// 9. Extensions Catalogue
// ============================================================================


QJsonObject RuntimeIpcV2::radioStatusJson() const
{
    QJsonArray profilesArr;
    const QString activeProfile = m_core.activeRadioProfile().name;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        profilesArr.append(QJsonObject{
            {QStringLiteral("name"), p.name},
            {QStringLiteral("active"), p.name == activeProfile},
            {QStringLiteral("created_at"), p.createdAtUtc},
            {QStringLiteral("modified_at"), p.modifiedAtUtc},
        });
    }

    QJsonArray tasteSeedsArr;
    QMap<QString, TasteProfile> seeds;
    QString seedErr;
    if (TasteProfiles::load(&seeds, &seedErr)) {
        for (auto it = seeds.cbegin(); it != seeds.cend(); ++it) {
            tasteSeedsArr.append(it.key());
        }
    }

    QJsonArray seedPaths;
    for (const QString &p : m_core.m_radioSessionSeedPaths) {
        seedPaths.append(TrackJson::publicPath(p));
    }

    return {
        {QStringLiteral("active"), m_core.m_player != nullptr && m_core.m_player->radioActive()},
        {QStringLiteral("loading"), m_core.radioLoading()},
        {QStringLiteral("kind"), m_core.m_radioSessionKind},
        {QStringLiteral("seed"), QJsonObject{
            {QStringLiteral("path"), TrackJson::publicPath(m_core.m_radioSessionSeedPath)},
            {QStringLiteral("paths"), seedPaths},
            {QStringLiteral("artist"), m_core.m_radioSessionArtistName},
            {QStringLiteral("taste_seed"), m_core.activeTasteSeedName()},
        }},
        {QStringLiteral("exploration"), m_core.radioExploration()},
        {QStringLiteral("batch_size"), m_core.radioBatchSize()},
        {QStringLiteral("refill_threshold"), m_core.radioRefillThreshold()},
        {QStringLiteral("anchor_mode"), m_core.radioAnchorMode()},
        {QStringLiteral("adventurous"), m_core.radioAdventurous()},
        {QStringLiteral("active_profile"), activeProfile},
        {QStringLiteral("profiles"), profilesArr},
        {QStringLiteral("taste_seeds"), tasteSeedsArr},
    };
}

QJsonObject RuntimeIpcV2::handleRadioStatus()
{
    return radioStatusJson();
}

QJsonObject RuntimeIpcV2::handleRadioToggle(const QJsonObject &args)
{
    if (m_core.m_player != nullptr && m_core.m_player->radioActive()) {
        m_core.stopRadio();
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("stopped"));
        return out;
    }

    const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
    if (!artist.isEmpty()) {
        const bool accepted = m_core.startArtistRadio(artist);
        if (!accepted) {
            return makeError(QStringLiteral("Artist radio could not be started"), QStringLiteral("unknown-artist"));
        }
        QJsonObject out = radioStatusJson();
        out.insert(QStringLiteral("action"), QStringLiteral("started"));
        return out;
    }

    QStringList seedPaths;
    if (args.contains(QStringLiteral("seed_paths")) && args.value(QStringLiteral("seed_paths")).isArray()) {
        for (const auto &v : args.value(QStringLiteral("seed_paths")).toArray()) {
            const QString p = v.toString();
            if (!p.isEmpty()) seedPaths.append(p);
        }
    }
    if (seedPaths.isEmpty() && m_core.m_player != nullptr) {
        const QString cur = m_core.m_player->currentTrack().path;
        if (!cur.isEmpty()) seedPaths.append(cur);
    }
    if (seedPaths.isEmpty()) {
        return makeError(QStringLiteral("radio-toggle needs \"seed_paths\", \"artist\", or a current track"),
                         QStringLiteral("unavailable"));
    }
    const bool started = m_core.startRadio(seedPaths);
    if (!started) {
        return makeError(QStringLiteral("Radio could not be started from the supplied seed"),
                         QStringLiteral("unknown-track"));
    }
    QJsonObject out = radioStatusJson();
    out.insert(QStringLiteral("action"), QStringLiteral("started"));
    return out;
}

QJsonObject RuntimeIpcV2::handleExtensionRadioStart(const QJsonObject &args, const QString &actor)
{
    const auto *track = navigationTrack(args);
    const auto session = track && m_core.m_extensions
        ? m_core.m_extensions->readyTrackSession(*track, QStringLiteral("radio")) : std::nullopt;
    if (!session)
        return makeError(QStringLiteral("Extension radio is unavailable for this track"), QStringLiteral("unavailable"));
    if (args.value(QStringLiteral("target")).toObject() != trackSessionJson(*session))
        return makeError(QStringLiteral("Extension radio target is stale"), QStringLiteral("stale_connection"));

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const auto media = MediaRef::fromUri(track->path);
    const auto occurrence = track->queueOccurrenceId;
    const auto revision = m_core.m_player->queueRevision();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("item");
    seed.id = media->item;
    m_core.m_extensions->startExtensionRadio(session->extension, seed, {},
        [this, session, occurrence, revision, actor, reply = std::move(reply)](auto result) {
            if (!result.ok() || !result.value)
                return reply(makeError(result.error.message.isEmpty() ? QStringLiteral("Extension radio could not start")
                                                                      : result.error.message, result.error.code));
            if (result.value->tracks.isEmpty())
                return reply(makeError(QStringLiteral("Extension radio returned no tracks"), QStringLiteral("empty-radio")));
            const auto *current = navigationTrack({{QStringLiteral("occurrence_id"), occurrence}});
            if (!current || m_core.m_player->queueRevision() != revision
                || m_core.m_extensions->readyTrackSession(*current, QStringLiteral("radio")) != session)
                return reply(makeError(QStringLiteral("Extension radio target changed"), QStringLiteral("stale_navigation")));
            auto receipt = m_core.startServiceRadioQueue(*session, *current, *result.value, actor);
            if (receipt.contains(QStringLiteral("error"))) return reply(std::move(receipt));
            receipt.insert(QStringLiteral("started"), true);
            receipt.insert(QStringLiteral("title"), result.value->title);
            reply(std::move(receipt));
        }, session->connection.id);
    return {};
}

QJsonObject RuntimeIpcV2::handleRadioRefresh(const QJsonObject &args)
{
    if (m_core.m_player == nullptr) return makeError(QStringLiteral("Player is unavailable"));
    int targetRow = m_core.m_player->queueIndex();
    if (args.contains(QStringLiteral("occurrence_id"))) {
        const QString occ = args.value(QStringLiteral("occurrence_id")).toString();
        targetRow = m_core.m_player->indexOfOccurrence(occ);
        if (targetRow < 0) {
            return makeError(QStringLiteral("Target queue occurrence was not found"), QStringLiteral("not-found"));
        }
    } else if (args.contains(QStringLiteral("row"))) {
        targetRow = args.value(QStringLiteral("row")).toInt(-1);
    }
    if (targetRow < 0 || targetRow >= m_core.m_player->queue().size()) {
        return makeError(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
    }
    const bool refreshed = m_core.refreshRadioPicksBelow(targetRow);
    return {
        {QStringLiteral("refreshed"), refreshed},
        {QStringLiteral("row"), targetRow},
        {QStringLiteral("status"), m_core.ipcStatus()},
    };
}

QJsonObject RuntimeIpcV2::handleRadioConfigSet(const QJsonObject &args)
{
    const bool persist = args.value(QStringLiteral("persist")).toBool(true);
    if (args.contains(QStringLiteral("exploration"))) {
        m_core.setRadioExploration(args.value(QStringLiteral("exploration")).toInt(m_core.radioExploration()), persist);
    }
    if (args.contains(QStringLiteral("batch_size"))) {
        m_core.setRadioBatchSize(args.value(QStringLiteral("batch_size")).toInt(m_core.radioBatchSize()));
    }
    if (args.contains(QStringLiteral("refill_threshold"))) {
        m_core.setRadioRefillThreshold(args.value(QStringLiteral("refill_threshold")).toInt(m_core.radioRefillThreshold()));
    }
    if (args.contains(QStringLiteral("anchor_mode"))) {
        m_core.setRadioAnchorMode(args.value(QStringLiteral("anchor_mode")).toString());
    }
    if (args.contains(QStringLiteral("adventurous"))) {
        m_core.setRadioAdventurous(args.value(QStringLiteral("adventurous")).toBool());
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("config")});
    return radioStatusJson();
}


QJsonObject RuntimeIpcV2::handleRatingTagsSync(const QJsonObject &args)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service) return makeError(QStringLiteral("Rating tag sync is unavailable"));
    const auto scope = args.value(QStringLiteral("scope")).toString();
    if (scope != QLatin1String("track") && scope != QLatin1String("artist") && scope != QLatin1String("all")) {
        return makeError(QStringLiteral("Choose track, artist, or all"), QStringLiteral("invalid-request"));
    }
    if (service->isolated()) {
        return {{QStringLiteral("review_required"), true}};
    }
    if (scope == QLatin1String("track")) {
        if (!m_core.m_player || m_core.m_player->currentTrack().path.isEmpty()) {
            return makeError(QStringLiteral("There is no current track"), QStringLiteral("not-found"));
        }
        service->syncCurrentTrack();
    } else if (scope == QLatin1String("artist")) {
        const auto artist = args.value(QStringLiteral("artist")).toString().trimmed();
        if (artist.isEmpty()) return makeError(QStringLiteral("Choose an artist"), QStringLiteral("invalid-request"));
        service->syncArtist(artist);
    } else {
        service->syncAll();
    }
    return {{QStringLiteral("requested"), true}, {QStringLiteral("running"), service->running()}};
}

QJsonObject RuntimeIpcV2::handleRatingReview(const QJsonObject &args, bool resolve)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service || !service->isolated()) return makeError(QStringLiteral("Core rating review is unavailable"));
    const auto action = args.value(QStringLiteral("action")).toString();
    const auto token = args.value(QStringLiteral("token")).toString();
    const auto recording = args.value(QStringLiteral("recording")).toString();
    const auto path = args.value(QStringLiteral("path")).toString();
    const auto split = args.value(QStringLiteral("split")).toString();
    const auto before = args.value(QStringLiteral("before")).toInteger(0);
    const bool splitAction = resolve && action == QLatin1String("split_recording");
    if (resolve && !splitAction && (token.isEmpty() || (action != QLatin1String("apply") && action != QLatin1String("keep_file")))) {
        return makeError(QStringLiteral("Choose a current review item and action"), QStringLiteral("invalid-request"));
    }
    if (splitAction && args.value(QStringLiteral("link")).toString().isEmpty()) {
        return makeError(QStringLiteral("Choose a recording match to split"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (splitAction) {
        service->splitRecording(args.value(QStringLiteral("link")).toString().toStdString(),
            [send](std::string id, QString error) {
                if (*send) (*send)(error.isEmpty() ? QJsonObject{{QStringLiteral("split"), QString::fromStdString(id)}}
                                                 : makeError(error, QStringLiteral("rating-review-error")));
            });
        return {};
    }

    const auto finish = [service, send, token, resolve, action, path, recording]
        (std::string subject, std::vector<muzaiten::domain::RatingReviewRow> rows,
         std::vector<muzaiten::domain::RatingSplitChoice> splits, QString error) {
        if (!*send) return;
        if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("rating-review-error")));
        if (resolve) {
            const auto row = std::ranges::find_if(rows, [&](const auto &entry) { return reviewToken(entry) == token; });
            const bool apply = action == QLatin1String("apply");
            if (row == rows.end() || !canResolveRatingRow(*row, apply)) {
                return (*send)(makeError(QStringLiteral("The rating review item changed"), QStringLiteral("stale-precondition")));
            }
            service->resolve(*row, apply, [send](QString failure) {
                if (*send) (*send)(failure.isEmpty() ? QJsonObject{{QStringLiteral("resolved"), true}}
                                                    : makeError(failure, QStringLiteral("rating-review-error")));
            });
            return;
        }
        QJsonArray items, choices;
        for (const auto &row : rows) items.append(ratingReviewRowJson(row));
        for (const auto &choice : splits) {
            choices.append(QJsonObject{{QStringLiteral("link"), QString::fromStdString(choice.link)},
                {QStringLiteral("left"), QString::fromStdString(choice.left)},
                {QStringLiteral("right"), QString::fromStdString(choice.right)}, {QStringLiteral("split"), choice.split}});
        }
        QJsonObject out{{QStringLiteral("items"), items}, {QStringLiteral("splits"), choices},
            {QStringLiteral("recording"), QString::fromStdString(subject)}};
        if (path.isEmpty() && recording.isEmpty() && !rows.empty()) {
            out.insert(QStringLiteral("before"), static_cast<qint64>(rows.back().target.id));
        }
        (*send)(out);
    };
    if (!recording.isEmpty() || !path.isEmpty()) {
        Track track;
        track.path = path;
        service->reviewRecording(std::move(track), recording.toStdString(),
            split.isEmpty() ? std::nullopt : std::optional(split.toStdString()), finish);
    } else {
        service->review(before > 0 ? std::optional<std::int64_t>(before) : std::nullopt,
            [finish](auto rows, auto error) { finish({}, std::move(rows), {}, std::move(error)); });
    }
    return {};
}

QJsonObject RuntimeIpcV2::handlePersonalAnnotation(const QJsonObject &args, bool resolve, bool clearRating)
{
    using namespace muzaiten::domain;
    auto recording = args.value(QStringLiteral("recording")).toString();
    auto path = args.value(QStringLiteral("path")).toString();
    const auto connection = args.value(QStringLiteral("extension_connection_id")).toString();
    if (!resolve && recording.isEmpty() && isExtensionMedia(path)) {
        const auto track = findCachedExtensionTrack(path, connection);
        if (track && track->localCatalogue) recording = track->localCatalogue->recording;
        if (recording.isEmpty() && m_core.m_player) {
            for (const auto &row : m_core.m_player->queue()) {
                if (row.path == path && row.extensionConnectionId == connection && row.localCatalogue) {
                    recording = row.localCatalogue->recording;
                    break;
                }
            }
        }
        path.clear();
    }
    if ((!recording.startsWith(QLatin1String("recording_")) && (resolve || path.isEmpty()))
        || !m_core.m_catalogueOwner || !m_core.m_ratingSyncService) {
        return makeError(QStringLiteral("Choose an accepted Core recording"), QStringLiteral("invalid-request"));
    }

    const auto kind = args.value(QStringLiteral("kind")).toString();
    const auto value = args.value(QStringLiteral("value"));
    const bool preference = kind == QLatin1String("preference");
    const auto heads = args.value(QStringLiteral("expected_heads"));
    if (resolve && ((!preference && kind != QLatin1String("rating")) || !heads.isArray()
        || heads.toArray().isEmpty() || heads.toArray().size() > 1024
        || (preference ? (!value.isNull() && value != QLatin1String("like") && value != QLatin1String("dislike"))
                       : (!value.isNull() && (value.toInt(-1) < 0 || value.toInt(-1) > 100))))) {
        return makeError(QStringLiteral("Choose a valid resolution and the inspected revision heads"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> expected;
    for (const auto &head : heads.toArray()) {
        if (!head.isString() || head.toString().isEmpty()) {
            return makeError(QStringLiteral("Invalid annotation revision head"), QStringLiteral("invalid-request"));
        }
        expected.push_back(head.toString().toStdString());
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (resolve) {
        const QString resolvedPref = preference ? value.toString(QStringLiteral("clear")) : QString{};
        m_core.m_ratingSyncService->editPersonalAnnotation(recording,
            resolvedPref, value.toInt(-1), std::move(expected),
            [this, send, recording, preference, resolvedPref](QString id, QString error) {
                if (!*send) return;
                if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                if (preference && m_core.m_player != nullptr) {
                    m_core.m_player->updateTrackPreference({}, resolvedPref, recording);
                }
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                (*send)({{QStringLiteral("recording"), recording}, {QStringLiteral("edit"), id}});
            });
        return {};
    }
    auto out = std::make_shared<QJsonObject>();
    auto ratingHeads = std::make_shared<std::vector<std::string>>();
    const auto read = m_core.m_catalogueOwner->readPair(m_alive.token(),
        [recording, path, out, clearRating, ratingHeads](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
            const auto install = snapshot.core.installation();
            if (!install) return std::unexpected(install.error());
            std::string subject = recording.toStdString();
            if (subject.empty()) {
                const auto selected = snapshot.core.ratingSelection(path.toUtf8().toStdString());
                if (!selected) return std::unexpected(selected.error());
                if (!*selected) return std::unexpected(CoreError{CoreErrorCode::Rejected, "No accepted recording for this path"});
                subject = (*selected)->recording;
            }
            const auto views = snapshot.core.personalViews(install->listener, std::span(&subject, 1));
            if (!views) return std::unexpected(views.error());
            if (views->empty()) return {};
            if (clearRating) {
                const auto &ratings = views->front().ratings;
                if (ratings.conflict()) {
                    return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Inspect and resolve the rating conflict first"});
                }
                for (const auto &head : ratings.heads) ratingHeads->push_back(head.id);
            }
            const auto expose = [](const AnnotationView &view) {
                QJsonArray revisionHeads, values;
                for (const auto &head : view.heads) {
                    revisionHeads.append(QString::fromStdString(head.id));
                    QJsonValue annotationValue;
                    if (head.value) {
                        if (const auto *number = std::get_if<std::uint64_t>(&head.value->data)) annotationValue = static_cast<qint64>(*number);
                        else if (const auto *text = std::get_if<std::string>(&head.value->data)) annotationValue = QString::fromStdString(*text);
                    }
                    const auto state = head.state == PersonalState::Set ? QStringLiteral("set")
                        : head.state == PersonalState::Cleared ? QStringLiteral("cleared")
                        : head.state == PersonalState::Erased ? QStringLiteral("erased")
                        : head.state == PersonalState::Withheld ? QStringLiteral("withheld")
                        : QStringLiteral("unknown");
                    values.append(QJsonObject{{QStringLiteral("id"), QString::fromStdString(head.id)},
                        {QStringLiteral("state"), state}, {QStringLiteral("origin"), QString::fromStdString(head.origin)},
                        {QStringLiteral("value"), annotationValue}});
                }
                return QJsonObject{{QStringLiteral("heads"), revisionHeads}, {QStringLiteral("values"), values},
                                   {QStringLiteral("conflict"), view.conflict()}};
            };
            *out = {{QStringLiteral("recording"), QString::fromStdString(subject)},
                {QStringLiteral("rating"), expose(views->front().ratings)},
                {QStringLiteral("preference"), expose(views->front().preference.group)}};
            return {};
        }, [this, send, out, clearRating, ratingHeads](CoreResult<PairedCut> result) {
            if (!*send) return;
            if (!result) return (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("annotation-error")));
            if (!clearRating) return (*send)(*out);
            const auto subject = out->value(QStringLiteral("recording")).toString();
            m_core.m_ratingSyncService->editPersonalAnnotation(subject, {}, -1, std::move(*ratingHeads),
                [this, send, subject](QString id, QString error) {
                    if (!*send) return;
                    if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                    (*send)({{QStringLiteral("recording"), subject}, {QStringLiteral("edit"), id}});
                });
        });
    if (!read && *send) (*send)(makeError(QString::fromStdString(read.error().detail), QStringLiteral("annotation-error")));
    return {};
}

QJsonObject RuntimeIpcV2::handleDuplicateCopies(const QJsonObject &args, bool edit)
{
    using namespace muzaiten::domain;
    const auto group = args.value(QStringLiteral("group_id")).toInteger(-1);
    const auto path = args.value(QStringLiteral("path"));
    if (edit && (group < 0 || (!path.isUndefined() && !path.isString()))) {
        return makeError(QStringLiteral("Choose a duplicate group and copy"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (edit && m_core.m_selectedHistory) {
        m_core.editContentGroupPin(group, path.toString(), m_alive.token(), [this, send](CoreResult<void> result) {
            if (!*send) return;
            if (result) {
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
                (*send)({{QStringLiteral("updated"), true}});
            } else {
                (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("duplicate-pin-error")));
            }
        });
        return {};
    }
    if (edit) {
        if (!m_core.m_database) {
            (*send)(makeError(QStringLiteral("The library is unavailable")));
            return {};
        }
        FeatureStore features(m_core.featuresPath());
        if (!features.isOpen() || features.pathsInGroup(group).size() < 2
            || (!path.toString().isEmpty() && !features.pathsInGroup(group).contains(path.toString()))) {
            (*send)(makeError(QStringLiteral("The selected duplicate group or copy is unavailable"), QStringLiteral("not-found")));
            return {};
        }
        const bool ok = path.toString().isEmpty() ? m_core.m_database->removeContentGroupPin(group)
            : m_core.m_database->setContentGroupPin(group, path.toString());
        if (ok) publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
        (*send)(ok ? QJsonObject{{QStringLiteral("updated"), true}} : makeError(m_core.m_database->lastError()));
        return {};
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(ctx->token(), 1, [](LibraryReader::Stores &stores) {
        if (!stores.selectedCatalogue) return AudioAnalysisData::loadDuplicateGroups(stores.library, stores.features);
        const auto core = CoreStore::open(*stores.selectedCatalogue);
        if (!core) throw std::runtime_error(core.error().detail);
        auto groups = AudioAnalysisData::loadDuplicateGroups(*core, stores.library, stores.features);
        if (!groups) throw std::runtime_error(groups.error().detail);
        return std::move(*groups);
    }, [ctx, send](Async::Result<QVector<AudioAnalysisData::DuplicateGroup>> result) {
        if (!*send) return;
        if (!result.ok() || !result.value) return (*send)(makeError(result.error.message, QStringLiteral("duplicate-list-error")));
        QJsonArray list;
        for (const auto &duplicate : *result.value) {
            QJsonArray copies;
            for (const auto &copy : duplicate.copies) {
                copies.append(QJsonObject{{QStringLiteral("path"), copy.path}, {QStringLiteral("title"), copy.title},
                    {QStringLiteral("artist"), copy.artist}, {QStringLiteral("album"), copy.album},
                    {QStringLiteral("codec"), copy.codec}, {QStringLiteral("bit_depth"), copy.bitDepth},
                    {QStringLiteral("sample_rate_hz"), copy.sampleRateHz}, {QStringLiteral("bitrate_kbps"), copy.bitrateKbps},
                    {QStringLiteral("size_bytes"), pathFileSizeQ(copy.path)}, {QStringLiteral("quality"), copy.qualitySummary},
                    {QStringLiteral("pinned"), copy.pinned}, {QStringLiteral("best"), copy.best}});
            }
            list.append(QJsonObject{{QStringLiteral("id"), duplicate.groupId}, {QStringLiteral("copies"), copies}});
        }
        (*send)({{QStringLiteral("groups"), list}});
    });
    return {};
}

QJsonObject RuntimeIpcV2::handleRadioProfileEdit(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    const QString expected = args.value(QStringLiteral("expected_profile")).toString();
    const RadioProfile before = m_core.activeRadioProfile();
    if (!expected.isEmpty() && expected != before.name) {
        return makeError(QStringLiteral("The active radio profile changed"), QStringLiteral("stale-precondition"));
    }

    bool ok = false;
    if (action == QLatin1String("create") || action == QLatin1String("duplicate") || action == QLatin1String("rename")) {
        if (name.isEmpty() || name.size() > RadioProfileExchange::MaximumNameLength) {
            return makeError(QStringLiteral("Enter a profile name from 1 to 200 characters"), QStringLiteral("invalid-request"));
        }
        ok = action == QLatin1String("rename") ? m_core.renameActiveRadioProfile(name)
            : m_core.createRadioProfile(name, action == QLatin1String("duplicate"));
    } else if (action == QLatin1String("delete")) {
        ok = m_core.deleteActiveRadioProfile();
    } else if (action == QLatin1String("reset")) {
        ok = m_core.resetActiveRadioProfile();
    } else if (action == QLatin1String("settings")) {
        RadioProfile draft = before;
        const auto weights = args.value(QStringLiteral("weights"));
        const auto decay = args.value(QStringLiteral("session_decay"));
        if ((!weights.isUndefined() && !weights.isObject()) || (!decay.isUndefined() && !decay.isObject())) {
            return makeError(QStringLiteral("Weights and session decay must be JSON objects"), QStringLiteral("invalid-request"));
        }
        const auto values = weights.toObject();
        for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
            const auto specs = TrackScorer::weightSpecs();
            const auto spec = std::ranges::find(specs, it.key(), &TrackScorer::WeightSpec::key);
            if (spec == specs.end() || !it.value().isDouble()
                || it.value().toDouble() < spec->minimum || it.value().toDouble() > spec->maximum) {
                return makeError(QStringLiteral("Invalid radio weight: %1").arg(it.key()), QStringLiteral("invalid-request"));
            }
            TrackScorer::setWeightValue(draft.weights, it.key(), it.value().toDouble());
        }
        const auto decayValues = decay.toObject();
        for (auto it = decayValues.constBegin(); it != decayValues.constEnd(); ++it) {
            const auto value = it.value();
            if (it.key() == QLatin1String("start_after") && value.toInt(-1) >= 1 && value.toInt(-1) <= 1000) {
                draft.sessionDecay.decayStartTrack = value.toInt();
            } else if (it.key() == QLatin1String("curve")
                       && (value == QLatin1String("linear") || value == QLatin1String("exponential"))) {
                draft.sessionDecay.decayCurve = value == QLatin1String("exponential") ? 1.0 : 0.0;
            } else if (value.isDouble() && value.toDouble() >= 0 && value.toDouble() <= 1
                       && it.key() == QLatin1String("novelty_floor")) {
                draft.sessionDecay.noveltyDecayFloor = value.toDouble();
            } else if (value.isDouble() && value.toDouble() >= 0 && value.toDouble() <= 1
                       && it.key() == QLatin1String("rating_floor")) {
                draft.sessionDecay.ratingDecayFloor = value.toDouble();
            } else {
                return makeError(QStringLiteral("Invalid session decay setting: %1").arg(it.key()), QStringLiteral("invalid-request"));
            }
        }
        if (draft == before) return handleRadioProfilesList();
        draft.origin = RadioProfile::Origin::Manual;
        ok = m_core.previewActiveRadioProfile(draft) && m_core.commitActiveRadioProfilePreview();
        if (!ok) m_core.restoreActiveRadioProfile(before);
    } else {
        return makeError(QStringLiteral("Unknown radio profile action"), QStringLiteral("invalid-request"));
    }

    if (!ok) return makeError(QStringLiteral("The radio profile change could not be saved"), QStringLiteral("profile-error"));
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return handleRadioProfilesList();
}

QJsonObject RuntimeIpcV2::handleRadioProfileExchange(const QJsonObject &args)
{
    const auto path = args.value(QStringLiteral("path")).toString().trimmed();
    const auto action = args.value(QStringLiteral("action")).toString();
    if (path.isEmpty() || !path.startsWith(u'/')) {
        return makeError(QStringLiteral("Choose an absolute path for the radio profile"), QStringLiteral("invalid-request"));
    }
    QString error;
    if (action == QLatin1String("export")) {
        if (!RadioProfileExchange::write(path, m_core.activeRadioProfile(),
                args.value(QStringLiteral("allow_learned")).toBool(),
                args.value(QStringLiteral("replace")).toBool(), &error)) {
            return makeError(error, QStringLiteral("profile-export-failed"));
        }
        return {{QStringLiteral("exported"), true}};
    }
    if (action != QLatin1String("import")) {
        return makeError(QStringLiteral("Choose import or export"), QStringLiteral("invalid-request"));
    }
    RadioProfile profile;
    if (!RadioProfileExchange::read(path, &profile, &error)
        || !m_core.importRadioProfile(profile, args.value(QStringLiteral("replace")).toBool(), &error)) {
        return makeError(error, QStringLiteral("profile-import-failed"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return handleRadioProfilesList();
}

QJsonObject RuntimeIpcV2::handleRadioProfilesList()
{
    const QString activeName = m_core.activeRadioProfile().name;
    const int exploration = m_core.radioExploration();
    const int batchSize = m_core.radioBatchSize();
    const int refillThreshold = m_core.radioRefillThreshold();
    const QString anchorMode = m_core.radioAnchorMode();
    const auto specs = TrackScorer::weightSpecs();

    QJsonArray weightSpecs;
    for (const auto &spec : specs) {
        weightSpecs.append(QJsonObject{{QStringLiteral("key"), spec.key}, {QStringLiteral("label"), spec.label},
            {QStringLiteral("minimum"), spec.minimum}, {QStringLiteral("maximum"), spec.maximum}});
    }
    QJsonArray profilesArr;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        QJsonObject weightsObj;
        for (const TrackScorer::WeightSpec &spec : specs) {
            double val = spec.defaultValue;
            TrackScorer::weightValue(p.weights, spec.key, &val);
            weightsObj.insert(spec.key, val);
        }
        profilesArr.append(QJsonObject{
            {QStringLiteral("name"), p.name},
            {QStringLiteral("active"), p.name == activeName},
            {QStringLiteral("exploration"), exploration},
            {QStringLiteral("batch_size"), batchSize},
            {QStringLiteral("refill_threshold"), refillThreshold},
            {QStringLiteral("anchor_mode"), anchorMode},
            {QStringLiteral("created_at"), p.createdAtUtc},
            {QStringLiteral("modified_at"), p.modifiedAtUtc},
            {QStringLiteral("weights"), weightsObj},
            {QStringLiteral("session_decay"), QJsonObject{
                {QStringLiteral("start_after"), p.sessionDecay.decayStartTrack},
                {QStringLiteral("curve"), p.sessionDecay.decayCurve >= 0.5 ? QStringLiteral("exponential") : QStringLiteral("linear")},
                {QStringLiteral("novelty_floor"), p.sessionDecay.noveltyDecayFloor},
                {QStringLiteral("rating_floor"), p.sessionDecay.ratingDecayFloor},
            }},
        });
    }

    return {
        {QStringLiteral("active_profile"), activeName},
        {QStringLiteral("exploration"), exploration},
        {QStringLiteral("batch_size"), batchSize},
        {QStringLiteral("refill_threshold"), refillThreshold},
        {QStringLiteral("anchor_mode"), anchorMode},
        {QStringLiteral("adventurous"), m_core.radioAdventurous()},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("profiles"), profilesArr},
        {QStringLiteral("weight_specs"), weightSpecs},
    };
}

QJsonObject RuntimeIpcV2::handleRadioProfileSelect(const QJsonObject &args)
{
    const QString name = args.value(QStringLiteral("name")).toString().trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("radio-profile-select requires \"name\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.selectRadioProfile(name)) {
        return makeError(QStringLiteral("Radio profile not found"), QStringLiteral("not-found"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return {
        {QStringLiteral("active_profile"), m_core.activeRadioProfile().name},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("status"), radioStatusJson()},
    };
}

QJsonObject RuntimeIpcV2::handleRadioProfileUndo()
{
    const bool applied = m_core.undoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    QJsonObject out = rankingConfigJson();
    out.insert(QStringLiteral("applied"), applied);
    return out;
}

QJsonObject RuntimeIpcV2::handleRadioProfileRedo()
{
    const bool applied = m_core.redoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    QJsonObject out = rankingConfigJson();
    out.insert(QStringLiteral("applied"), applied);
    return out;
}

QJsonArray RuntimeIpcV2::collectExclusionsJson() const
{
    QJsonArray out;
    if (m_core.m_database == nullptr) return out;

    QStringList neverRadio = m_core.m_database->flaggedPaths(Database::TrackFlag::NeverRadio).values();
    std::sort(neverRadio.begin(), neverRadio.end());
    for (const QString &path : neverRadio) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("track")},
            {QStringLiteral("value"), TrackJson::publicPath(path)},
        });
    }

    QStringList ignoredGenres = m_core.m_database->ignoredRadioGenres().values();
    std::sort(ignoredGenres.begin(), ignoredGenres.end());
    for (const QString &genre : ignoredGenres) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("genre")},
            {QStringLiteral("value"), genre},
        });
    }

    const Search::RankConfig rankCfg = Search::RankConfig::fromJsonString(
        m_core.m_database->setting(QStringLiteral("search.ranking")));
    for (const Search::ExcludeRule &rule : rankCfg.excludes) {
        out.append(QJsonObject{
            {QStringLiteral("kind"), rule.scope == Search::ExcludeScope::Path
                 ? QStringLiteral("path")
                 : QStringLiteral("any")},
            {QStringLiteral("value"), rule.glob},
        });
    }

    const QJsonArray custom = QJsonDocument::fromJson(
        m_core.m_database->setting(QStringLiteral("taste.exclusions")).toUtf8()).array();
    for (const QJsonValue &v : custom) {
        const QJsonObject obj = v.toObject();
        const QString kind = obj.value(QStringLiteral("kind")).toString().trimmed().toLower();
        const QString value = obj.value(QStringLiteral("value")).toString().trimmed();
        if (!kind.isEmpty() && !value.isEmpty()) {
            out.append(QJsonObject{
                {QStringLiteral("kind"), kind},
                {QStringLiteral("value"), value},
            });
        }
    }
    return out;
}

QJsonObject RuntimeIpcV2::handleTasteProfileStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    struct ArtistAgg {
        QString name;
        double score = 0.0;
        int plays = 0;
    };
    struct GenreAgg {
        QString name;
        double score = 0.0;
        int plays = 0;
    };
    struct TrackAgg {
        QString title;
        QString artist;
        QString album;
        QString path;
        double score = 0.0;
        int plays = 0;
    };
    struct TasteSnapshot {
        int totalListens = 0;
        QVector<ArtistAgg> topArtists;
        QVector<GenreAgg> topGenres;
        QVector<TrackAgg> topTracks;
        QStringList coreIgnoredGenres;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> TasteSnapshot {
            TasteSnapshot snap;
            snap.totalListens = stores.totalListens();

            QHash<QString, Track> trackByPath;
            QHash<QString, QStringList> genresByPath;
            QHash<QString, QString> genreAliases;

            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto gs = core->genreSettings()) {
                        genreAliases = gs->aliases;
                        snap.coreIgnoredGenres = gs->ignored.values();
                    }
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        for (const auto &file : *files) {
                            trackByPath.insert(file.track.path, file.track);
                            genresByPath.insert(file.track.path, file.foldedGenres);
                        }
                    }
                }
            } else {
                genreAliases = stores.library.genreAliases();
                const QVector<Track> all = stores.library.allTracks();
                trackByPath.reserve(all.size());
                for (const Track &t : all) {
                    trackByPath.insert(t.path, t);
                    const QStringList genres = stores.library.genresForTrack(t.path);
                    if (!genres.isEmpty()) {
                        genresByPath.insert(t.path, genres);
                    }
                }
            }

            const QHash<QString, ListenHistoryStore::TrackAffinityRow> affinities = stores.history.trackAffinities();
            const QList<ListenHistoryStore::HistoryRow> listens = stores.historyRows(kMaxCollectionLimit, 0);

            QHash<QString, int> listenCountsByPath;
            QHash<QString, Track> fallbackTrackByPath;
            for (const ListenHistoryStore::HistoryRow &row : listens) {
                const QString key = !row.track.path.isEmpty()
                    ? row.track.path
                    : (row.track.artistName + QLatin1Char('\x1f') + row.track.title);
                ++listenCountsByPath[key];
                if (!fallbackTrackByPath.contains(key)) {
                    fallbackTrackByPath.insert(key, row.track);
                }
            }

            QSet<QString> allKeys;
            for (auto it = affinities.cbegin(); it != affinities.cend(); ++it) allKeys.insert(it.key());
            for (auto it = listenCountsByPath.cbegin(); it != listenCountsByPath.cend(); ++it) allKeys.insert(it.key());

            QHash<QString, ArtistAgg> artistMap;
            QHash<QString, GenreAgg> genreMap;

            for (const QString &key : allKeys) {
                const auto aff = affinities.value(key);
                const int plays = std::max({aff.listenCount, aff.baselineMax, listenCountsByPath.value(key)});
                if (plays <= 0 && aff.playEvents <= 0) continue;

                Track t = trackByPath.value(key);
                if (t.path.isEmpty()) t = fallbackTrackByPath.value(key);
                const QString title = !t.title.isEmpty()
                    ? t.title
                    : (!t.filename.isEmpty() ? t.filename : completeBaseNameQ(key));
                const QString artist = !t.artistName.isEmpty() ? t.artistName : t.albumArtistName;

                double score = static_cast<double>(plays)
                    + static_cast<double>(aff.finished) * 0.5
                    - static_cast<double>(aff.skipped) * 0.25;
                if (t.effectiveRating0To100 >= 0) {
                    score += (static_cast<double>(t.effectiveRating0To100) / 100.0) * 1.5;
                }
                if (score < 0.0) score = 0.0;

                snap.topTracks.push_back(TrackAgg{
                    title, artist, t.albumTitle, TrackJson::publicPath(t.path.isEmpty() ? key : t.path), score, plays});

                if (!artist.isEmpty()) {
                    const QString foldedArtist = artist.toLower();
                    auto &agg = artistMap[foldedArtist];
                    if (agg.name.isEmpty()) agg.name = artist;
                    agg.score += score;
                    agg.plays += plays;
                }

                const QStringList trackGenres = genresByPath.value(key);
                QSet<QString> seenCanon;
                for (const QString &g : trackGenres) {
                    const QString canon = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                    if (canon.isEmpty() || GenreTags::isNonGenre(canon) || seenCanon.contains(canon)) continue;
                    seenCanon.insert(canon);
                    auto &gAgg = genreMap[canon];
                    if (gAgg.name.isEmpty()) gAgg.name = canon;
                    gAgg.score += score;
                    gAgg.plays += plays;
                }
            }

            // Fallback to library genre counts when no listening history exists yet.
            if (genreMap.isEmpty()) {
                for (auto it = genresByPath.cbegin(); it != genresByPath.cend(); ++it) {
                    QSet<QString> seenCanon;
                    for (const QString &g : it.value()) {
                        const QString canon = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canon.isEmpty() || GenreTags::isNonGenre(canon) || seenCanon.contains(canon)) continue;
                        seenCanon.insert(canon);
                        auto &gAgg = genreMap[canon];
                        if (gAgg.name.isEmpty()) gAgg.name = canon;
                        gAgg.score += 1.0;
                    }
                }
            }

            snap.topArtists.reserve(artistMap.size());
            for (auto it = artistMap.cbegin(); it != artistMap.cend(); ++it) {
                snap.topArtists.push_back(it.value());
            }
            snap.topGenres.reserve(genreMap.size());
            for (auto it = genreMap.cbegin(); it != genreMap.cend(); ++it) {
                snap.topGenres.push_back(it.value());
            }

            std::sort(snap.topArtists.begin(), snap.topArtists.end(), [](const ArtistAgg &a, const ArtistAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
            });
            std::sort(snap.topGenres.begin(), snap.topGenres.end(), [](const GenreAgg &a, const GenreAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
            });
            std::sort(snap.topTracks.begin(), snap.topTracks.end(), [](const TrackAgg &a, const TrackAgg &b) {
                if (a.score != b.score) return a.score > b.score;
                if (a.plays != b.plays) return a.plays > b.plays;
                return a.title.compare(b.title, Qt::CaseInsensitive) < 0;
            });
            return snap;
        },
        [this, ctx, sharedReply](Async::Result<TasteSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Taste profile read failed")
                                                                     : res.error.message));
                return;
            }
            const TasteSnapshot &snap = *res.value;
            QJsonArray artistsArr;
            for (const ArtistAgg &a : snap.topArtists) {
                artistsArr.append(QJsonObject{
                    {QStringLiteral("name"), a.name},
                    {QStringLiteral("score"), std::round(a.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), a.plays},
                });
            }
            QJsonArray genresArr;
            for (const GenreAgg &g : snap.topGenres) {
                genresArr.append(QJsonObject{
                    {QStringLiteral("name"), g.name},
                    {QStringLiteral("score"), std::round(g.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), g.plays},
                });
            }
            QJsonArray tracksArr;
            for (const TrackAgg &t : snap.topTracks) {
                tracksArr.append(QJsonObject{
                    {QStringLiteral("title"), t.title},
                    {QStringLiteral("artist"), t.artist},
                    {QStringLiteral("album"), t.album},
                    {QStringLiteral("path"), t.path},
                    {QStringLiteral("score"), std::round(t.score * 100.0) / 100.0},
                    {QStringLiteral("plays"), t.plays},
                });
            }

            QJsonArray exclusions = collectExclusionsJson();
            if (m_core.m_selectedHistory && !snap.coreIgnoredGenres.isEmpty()) {
                QSet<QString> existingGenres;
                for (const QJsonValue &v : exclusions) {
                    const QJsonObject obj = v.toObject();
                    if (obj.value(QStringLiteral("kind")).toString() == QLatin1String("genre")) {
                        existingGenres.insert(obj.value(QStringLiteral("value")).toString());
                    }
                }
                QStringList sortedCore = snap.coreIgnoredGenres;
                std::sort(sortedCore.begin(), sortedCore.end());
                for (const QString &g : sortedCore) {
                    if (!existingGenres.contains(g)) {
                        exclusions.append(QJsonObject{
                            {QStringLiteral("kind"), QStringLiteral("genre")},
                            {QStringLiteral("value"), g},
                        });
                    }
                }
            }

            QJsonArray tasteSeeds;
            QMap<QString, TasteProfile> seeds;
            QString seedErr;
            if (TasteProfiles::load(&seeds, &seedErr)) {
                for (auto it = seeds.cbegin(); it != seeds.cend(); ++it) {
                    tasteSeeds.append(it.key());
                }
            }

            (*sharedReply)({
                {QStringLiteral("total_listens"), snap.totalListens},
                {QStringLiteral("top_artists"), artistsArr},
                {QStringLiteral("top_genres"), genresArr},
                {QStringLiteral("top_tracks"), tracksArr},
                {QStringLiteral("exclusions"), exclusions},
                {QStringLiteral("taste_seeds"), tasteSeeds},
                {QStringLiteral("active_taste_seed"), m_core.activeTasteSeedName()},
            });
        });
    return {};
}

QJsonObject RuntimeIpcV2::handleTasteProfileExclude(const QJsonObject &args)
{
    const QString kind = args.value(QStringLiteral("kind")).toString().trimmed().toLower();
    const QString value = args.value(QStringLiteral("value")).toString().trimmed();
    const bool remove = args.value(QStringLiteral("remove")).toBool(false);
    if (kind.isEmpty() || value.isEmpty()) {
        return makeError(QStringLiteral("taste-profile-exclude requires \"kind\" and \"value\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) {
        return makeError(QStringLiteral("Library database is unavailable"));
    }

    if (kind == QLatin1String("track")) {
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            const auto alive = m_alive.token();
            m_core.setTrackFlagForSongAsync(
                value, QStringLiteral("never_radio"), !remove,
                [this, alive, kind, value, remove, sharedReply](bool ok, const QStringList &) mutable {
                    if (!alive.alive() || !*sharedReply) return;
                    if (!ok) {
                        (*sharedReply)(makeError(QStringLiteral("Failed to update track exclusion")));
                        return;
                    }
                    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
                    (*sharedReply)({
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("value"), value},
                        {QStringLiteral("removed"), remove},
                        {QStringLiteral("exclusions"), collectExclusionsJson()},
                    });
                });
            return {};
        }
        if (!m_core.setTrackFlagForSong(value, QStringLiteral("never_radio"), !remove)) {
            return makeError(QStringLiteral("Track not found or could not update track exclusion"),
                             QStringLiteral("not-found"));
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("genre")) {
        const QString folded = GenreTags::folded(value);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("Genre name cannot be empty"), QStringLiteral("invalid-request"));
        }
        const muzaiten::domain::EditIgnoredRadioGenre edit{folded, !remove, !remove};
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
                return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            m_core.editGenreSettings(
                edit, m_alive.token(),
                [this, kind, folded, remove, sharedReply](muzaiten::domain::CoreResult<QString> res) mutable {
                    if (!*sharedReply) return;
                    if (!res) {
                        (*sharedReply)(makeError(QString::fromStdString(res.error().detail)));
                        return;
                    }
                    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
                    (*sharedReply)({
                        {QStringLiteral("kind"), kind},
                        {QStringLiteral("value"), *res},
                        {QStringLiteral("removed"), remove},
                        {QStringLiteral("exclusions"), collectExclusionsJson()},
                    });
                });
            return {};
        }
        QString err;
        const QString canonical = GenreCuration::editLegacySettings(*m_core.m_database, edit, err);
        if (!err.isEmpty()) {
            return makeError(err);
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), canonical},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("path") || kind == QLatin1String("any")) {
        Search::RankConfig cfg = Search::RankConfig::fromJsonString(
            m_core.m_database->setting(QStringLiteral("search.ranking")));
        const Search::ExcludeScope scope = kind == QLatin1String("path")
            ? Search::ExcludeScope::Path
            : Search::ExcludeScope::AnyField;
        if (remove) {
            cfg.excludes.removeIf([&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == value;
            });
        } else {
            const bool exists = std::ranges::any_of(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == value;
            });
            if (!exists) {
                cfg.excludes.push_back(Search::ExcludeRule{value, scope});
            }
        }
        if (!m_core.m_database->setSetting(QStringLiteral("search.ranking"), cfg.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("artist") || kind == QLatin1String("pattern") || kind == QLatin1String("album")) {
        QJsonArray current = QJsonDocument::fromJson(
            m_core.m_database->setting(QStringLiteral("taste.exclusions")).toUtf8()).array();
        QJsonArray next;
        bool exists = false;
        for (const QJsonValue &v : current) {
            const QJsonObject obj = v.toObject();
            const QString k = obj.value(QStringLiteral("kind")).toString().trimmed().toLower();
            const QString val = obj.value(QStringLiteral("value")).toString().trimmed();
            if (k.isEmpty() || val.isEmpty()) continue;
            if (k == kind && val.compare(value, Qt::CaseInsensitive) == 0) {
                exists = true;
                if (remove) continue;
            }
            next.append(QJsonObject{{QStringLiteral("kind"), k}, {QStringLiteral("value"), val}});
        }
        if (!remove && !exists) {
            next.append(QJsonObject{{QStringLiteral("kind"), kind}, {QStringLiteral("value"), value}});
        }
        if (!m_core.m_database->setSetting(
                QStringLiteral("taste.exclusions"),
                QString::fromUtf8(QJsonDocument(next).toJson(QJsonDocument::Compact)))) {
            return makeError(m_core.m_database->lastError());
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return {
            {QStringLiteral("kind"), kind},
            {QStringLiteral("value"), value},
            {QStringLiteral("removed"), remove},
            {QStringLiteral("exclusions"), collectExclusionsJson()},
        };
    }

    return makeError(QStringLiteral("taste-profile-exclude \"kind\" must be track, genre, artist, album, path, any, or pattern"),
                     QStringLiteral("invalid-request"));
}

QJsonObject RuntimeIpcV2::rankingConfigJson() const
{
    const RadioProfile &profile = m_core.activeRadioProfile();
    const auto specs = TrackScorer::weightSpecs();
    QJsonArray weightsArr;
    for (const TrackScorer::WeightSpec &spec : specs) {
        double currentVal = spec.defaultValue;
        TrackScorer::weightValue(profile.weights, spec.key, &currentVal);
        weightsArr.append(QJsonObject{
            {QStringLiteral("key"), spec.key},
            {QStringLiteral("label"), spec.label},
            {QStringLiteral("tooltip"), spec.tooltip},
            {QStringLiteral("value"), currentVal},
            {QStringLiteral("min"), spec.minimum},
            {QStringLiteral("max"), spec.maximum},
            {QStringLiteral("default_value"), spec.defaultValue},
            {QStringLiteral("fallback_only"), spec.fallbackOnly},
        });
    }

    const Search::RankConfig searchCfg = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting(QStringLiteral("search.ranking")))
        : Search::RankConfig::defaultConfig();
    const QJsonObject searchJson = searchCfg.toJson();

    return {
        {QStringLiteral("active_profile"), profile.name},
        {QStringLiteral("can_undo"), m_core.canUndoRadioProfile()},
        {QStringLiteral("can_redo"), m_core.canRedoRadioProfile()},
        {QStringLiteral("weights"), weightsArr},
        {QStringLiteral("rules"), searchJson.value(QStringLiteral("rules")).toArray()},
        {QStringLiteral("excludes"), searchJson.value(QStringLiteral("excludes")).toArray()},
    };
}

QJsonObject RuntimeIpcV2::handleRankingConfigGet()
{
    return rankingConfigJson();
}

QJsonObject RuntimeIpcV2::handleRankingConfigSet(const QJsonObject &args)
{
    const bool reset = args.value(QStringLiteral("reset")).toBool(false);
    if (reset) {
        m_core.resetActiveRadioProfile();
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting(QStringLiteral("search.ranking"),
                                          Search::RankConfig::defaultConfig().toJsonString());
        }
    }

    if (args.contains(QStringLiteral("weights"))) {
        RadioProfile updated = m_core.activeRadioProfile();
        const auto specs = TrackScorer::weightSpecs();
        QHash<QString, TrackScorer::WeightSpec> specByKey;
        for (const auto &s : specs) specByKey.insert(s.key, s);

        const QJsonValue rawWeights = args.value(QStringLiteral("weights"));
        auto applyEntry = [&](const QString &key, const QJsonValue &val) -> QString {
            const auto it = specByKey.constFind(key);
            if (it == specByKey.cend()) {
                return QStringLiteral("Unknown ranking weight key: %1").arg(key);
            }
            if (!val.isDouble()) {
                return QStringLiteral("Ranking weight \"%1\" must be numeric").arg(key);
            }
            const double num = val.toDouble();
            if (!std::isfinite(num)) {
                return QStringLiteral("Ranking weight \"%1\" must be finite").arg(key);
            }
            const double clamped = std::clamp(num, it->minimum, it->maximum);
            TrackScorer::setWeightValue(updated.weights, key, clamped);
            return {};
        };

        if (rawWeights.isObject()) {
            const QJsonObject obj = rawWeights.toObject();
            for (auto it = obj.cbegin(); it != obj.cend(); ++it) {
                const QString err = applyEntry(it.key(), it.value());
                if (!err.isEmpty()) return makeError(err, QStringLiteral("invalid-request"));
            }
        } else if (rawWeights.isArray()) {
            for (const QJsonValue &item : rawWeights.toArray()) {
                const QJsonObject obj = item.toObject();
                const QString err = applyEntry(obj.value(QStringLiteral("key")).toString(),
                                               obj.value(QStringLiteral("value")));
                if (!err.isEmpty()) return makeError(err, QStringLiteral("invalid-request"));
            }
        } else {
            return makeError(QStringLiteral("ranking-config-set \"weights\" must be an object or array"),
                             QStringLiteral("invalid-request"));
        }

        m_core.previewActiveRadioProfile(updated);
        m_core.commitActiveRadioProfilePreview();
    }

    if (m_core.m_database != nullptr
        && (args.contains(QStringLiteral("rules")) || args.contains(QStringLiteral("excludes")))) {
        Search::RankConfig current = Search::RankConfig::fromJsonString(
            m_core.m_database->setting(QStringLiteral("search.ranking")));
        QJsonObject merged = current.toJson();
        if (args.contains(QStringLiteral("rules")) && args.value(QStringLiteral("rules")).isArray()) {
            merged.insert(QStringLiteral("rules"), args.value(QStringLiteral("rules")).toArray());
        }
        if (args.contains(QStringLiteral("excludes")) && args.value(QStringLiteral("excludes")).isArray()) {
            merged.insert(QStringLiteral("excludes"), args.value(QStringLiteral("excludes")).toArray());
        }
        const Search::RankConfig parsed = Search::RankConfig::fromJson(merged);
        if (!m_core.m_database->setSetting(QStringLiteral("search.ranking"), parsed.toJsonString())) {
            return makeError(m_core.m_database->lastError());
        }
    }

    if (reset || args.contains(QStringLiteral("rules")) || args.contains(QStringLiteral("excludes"))) {
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
    }
    if (reset || args.contains(QStringLiteral("weights"))) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("weights")});
    }
    return rankingConfigJson();
}

void RuntimeIpcV2::replyWithGenreCurationStatus(IpcServer::Reply reply)
{
    struct GenreSnapshot {
        QVector<GenreCuration::ReportRow> rows;
        QHash<QString, QString> aliases;
        QSet<QString> ignored;
        int taggedTrackTotal = 0;
    };

    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(
        ctx->token(), 1,
        [](LibraryReader::Stores &stores) -> GenreSnapshot {
            GenreSnapshot snap;
            muzaiten::domain::GenreSettings settings;
            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (!core) throw std::runtime_error(core.error().detail);
                auto current = core->genreSettings();
                if (!current) throw std::runtime_error(current.error().detail);
                auto rows = GenreCuration::buildReportRows(*core, stores.library, *current, &snap.taggedTrackTotal);
                if (!rows) throw std::runtime_error(rows.error().detail);
                snap.rows = std::move(*rows);
                settings = std::move(*current);
            } else {
                snap.rows = GenreCuration::buildReportRows(stores.library, &snap.taggedTrackTotal);
                settings = GenreCuration::legacySettings(stores.library);
            }
            snap.aliases = std::move(settings.aliases);
            snap.ignored = std::move(settings.ignored);
            return snap;
        },
        [ctx, sharedReply](Async::Result<GenreSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.isEmpty() ? QStringLiteral("Genre curation read failed")
                                                                     : res.error.message));
                return;
            }
            const GenreSnapshot &snap = *res.value;
            QJsonArray genresArr;
            for (const GenreCuration::ReportRow &row : snap.rows) {
                const QString aliasOf = snap.aliases.value(row.genre);
                const bool hidden = snap.ignored.contains(row.canonical) || snap.ignored.contains(row.genre);
                genresArr.append(QJsonObject{
                    {QStringLiteral("name"), row.genre},
                    {QStringLiteral("track_count"), row.df},
                    {QStringLiteral("alias_of"), aliasOf},
                    {QStringLiteral("canonical"), row.canonical},
                    {QStringLiteral("hidden"), hidden},
                    {QStringLiteral("status"), row.status},
                    {QStringLiteral("idf"), std::round(row.idf * 1000.0) / 1000.0},
                    {QStringLiteral("sample_artists"), QJsonArray::fromStringList(row.sampleArtists)},
                    {QStringLiteral("flags"), QJsonArray::fromStringList(row.flags)},
                });
            }

            QStringList aliasKeys = snap.aliases.keys();
            std::sort(aliasKeys.begin(), aliasKeys.end());
            QJsonArray aliasesArr;
            for (const QString &from : aliasKeys) {
                aliasesArr.append(QJsonObject{
                    {QStringLiteral("from"), from},
                    {QStringLiteral("to"), snap.aliases.value(from)},
                });
            }

            QStringList hiddenList = snap.ignored.values();
            std::sort(hiddenList.begin(), hiddenList.end());
            (*sharedReply)({
                {QStringLiteral("genres"), genresArr},
                {QStringLiteral("aliases"), aliasesArr},
                {QStringLiteral("hidden"), QJsonArray::fromStringList(hiddenList)},
                {QStringLiteral("tagged_track_total"), snap.taggedTrackTotal},
            });
        });
}

QJsonObject RuntimeIpcV2::handleGenreCurationStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithGenreCurationStatus(std::move(reply));
    return {};
}

QJsonObject RuntimeIpcV2::handleGenreCurationSet(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString().trimmed().toLower();
    const QString genre = args.value(QStringLiteral("genre")).toString().trimmed();
    const QString target = args.value(QStringLiteral("target")).toString().trimmed();

    if (action != QLatin1String("alias") && action != QLatin1String("unalias")
        && action != QLatin1String("hide") && action != QLatin1String("unhide")
        && action != QLatin1String("reset")) {
        return makeError(QStringLiteral("genre-curation-set \"action\" must be alias, unalias, hide, unhide, or reset"),
                         QStringLiteral("invalid-request"));
    }

    QVector<muzaiten::domain::GenreSettingsEdit> edits;
    if (action == QLatin1String("alias")) {
        const auto valid = GenreCuration::validateAlias(genre, target);
        if (!valid.ok()) {
            return makeError(valid.error, QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{valid.aliasFolded, valid.canonicalFolded, {}});
    } else if (action == QLatin1String("unalias")) {
        const QString folded = GenreTags::folded(genre);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("genre-curation-set unalias requires \"genre\""),
                             QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
    } else if (action == QLatin1String("hide") || action == QLatin1String("unhide")) {
        const QString folded = GenreTags::folded(genre);
        if (folded.isEmpty()) {
            return makeError(QStringLiteral("genre-curation-set %1 requires \"genre\"").arg(action),
                             QStringLiteral("invalid-request"));
        }
        const bool hide = action == QLatin1String("hide");
        edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, hide, hide});
    } else if (action == QLatin1String("reset")) {
        const QString folded = GenreTags::folded(genre);
        if (!folded.isEmpty()) {
            edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, false, false});
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return {};
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    auto runCoreEdits = [this](QVector<muzaiten::domain::GenreSettingsEdit> pendingEdits, IpcServer::Reply finalReply) mutable {
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(finalReply));
        auto state = std::make_shared<std::pair<QVector<muzaiten::domain::GenreSettingsEdit>, qsizetype>>(
            std::move(pendingEdits), 0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, state, sharedReply, step]() mutable {
            if (state->second >= state->first.size()) {
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
                publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("genres")});
                if (*sharedReply) replyWithGenreCurationStatus(std::move(*sharedReply));
                *step = nullptr;
                return;
            }
            const auto edit = state->first.at(state->second++);
            m_core.editGenreSettings(
                edit, m_alive.token(),
                [sharedReply, step](muzaiten::domain::CoreResult<QString> res) mutable {
                    if (!res) {
                        if (*sharedReply) (*sharedReply)(makeError(QString::fromStdString(res.error().detail)));
                        *step = nullptr;
                        return;
                    }
                    (*step)();
                });
        };
        (*step)();
    };

    if (m_core.m_selectedHistory) {
        if (action == QLatin1String("reset") && edits.isEmpty()) {
            auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
            auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
            ensureLibraryReader()->read(
                ctx->token(), 1,
                [](LibraryReader::Stores &stores) -> muzaiten::domain::GenreSettings {
                    if (stores.selectedCatalogue != nullptr) {
                        const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                        if (!core) throw std::runtime_error(core.error().detail);
                        auto gs = core->genreSettings();
                        if (!gs) throw std::runtime_error(gs.error().detail);
                        return *gs;
                    }
                    return GenreCuration::legacySettings(stores.library);
                },
                [ctx, sharedReply, runCoreEdits = std::move(runCoreEdits)](
                    Async::Result<muzaiten::domain::GenreSettings> res) mutable {
                    if (!*sharedReply) return;
                    if (!res.ok() || !res.value) {
                        (*sharedReply)(makeError(res.error.message.isEmpty()
                                                     ? QStringLiteral("Failed to read genre settings")
                                                     : res.error.message));
                        return;
                    }
                    QVector<muzaiten::domain::GenreSettingsEdit> clearEdits;
                    for (auto it = res.value->aliases.cbegin(); it != res.value->aliases.cend(); ++it) {
                        clearEdits.push_back(muzaiten::domain::EditGenreAlias{it.key(), std::nullopt, {}});
                    }
                    for (const QString &g : res.value->ignored) {
                        clearEdits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
                    }
                    runCoreEdits(std::move(clearEdits), std::move(*sharedReply));
                });
            return {};
        }
        runCoreEdits(std::move(edits), std::move(reply));
        return {};
    }

    if (m_core.m_database == nullptr) {
        reply(makeError(QStringLiteral("Library database is unavailable")));
        return {};
    }
    if (action == QLatin1String("reset") && edits.isEmpty()) {
        const auto current = GenreCuration::legacySettings(*m_core.m_database);
        for (auto it = current.aliases.cbegin(); it != current.aliases.cend(); ++it) {
            edits.push_back(muzaiten::domain::EditGenreAlias{it.key(), std::nullopt, {}});
        }
        for (const QString &g : current.ignored) {
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
        }
    }
    for (const auto &edit : edits) {
        QString err;
        (void)GenreCuration::editLegacySettings(*m_core.m_database, edit, err);
        if (!err.isEmpty()) {
            reply(makeError(err));
            return {};
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("genres")});
    replyWithGenreCurationStatus(std::move(reply));
    return {};
}

// ============================================================================
// 11. Audio Analysis & Semantic Search
// ============================================================================

