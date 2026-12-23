#include "runtime/RuntimeIpcV2Internal.h"
#include "runtime/LocalFileError.h"

namespace {

using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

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

qint64 parseSnapshotSavedAt(const Json &snap)
{
    qint64 savedAt = jsonqt::int64Field(snap, "savedAt", 0);
    if (savedAt <= 0) {
        savedAt = static_cast<qint64>(jsonqt::doubleField(snap, "savedAt", 0.0));
    }
    return savedAt;
}

QString compositeSnapshotKey(const Json &snap)
{
    return QStringLiteral("%1|%2|%3")
        .arg(jsonqt::qstr(snap, "id"),
             QString::number(parseSnapshotSavedAt(snap)),
             jsonqt::qstr(snap, "name"));
}

QString synthesizeSnapshotName(const Json &snap, const QString &kind, qint64 savedAt, int ordinal)
{
    const QString explicitName = jsonqt::qstr(snap, "name").trimmed();
    if (!explicitName.isEmpty()) return explicitName;

    const QString ts = savedAt > 0
        ? formatEpochLocalYmdHm(savedAt)
        : QString{};
    const QString source = jsonqt::qstr(snap, "source").trimmed();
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

Json normalizeSnapshotEntry(const Json &snap, const QString &kind, int ordinal = 1)
{
    QString key = jsonqt::qstr(snap, "key");
    const QString id = jsonqt::qstr(snap, "id");
    if (key.isEmpty()) key = id;
    const qint64 savedAt = parseSnapshotSavedAt(snap);
    const int currentIndex = jsonqt::hasField(snap, "index")
        ? jsonqt::intField(snap, "index", -1)
        : jsonqt::intField(snap, "currentIndex", -1);
    const Json tracks = jsonqt::fieldArray(snap, "tracks");
    return Json{
        {"key", jsonqt::jstr(key)},
        {"id", jsonqt::jstr(id.isEmpty() ? key : id)},
        {"kind", jsonqt::jstr(kind)},
        {"name", jsonqt::jstr(synthesizeSnapshotName(snap, kind, savedAt, ordinal))},
        {"source", jsonqt::jstr(jsonqt::qstr(snap, "source"))},
        {"source_kind", jsonqt::jstr(jsonqt::qstr(snap, "sourceKind"))},
        {"source_name", jsonqt::jstr(jsonqt::qstr(snap, "sourceName"))},
        {"saved_at", static_cast<std::int64_t>(savedAt)},
        {"current_index", currentIndex},
        {"track_count", static_cast<int>(tracks.size())},
    };
}


QString reviewToken(const muzaiten::domain::RatingReviewRow &row)
{
    const auto toB64 = [](const std::string &s) {
        return QByteArray(s.data(), static_cast<qsizetype>(s.size())).toBase64().toStdString();
    };
    const Json identity = Json::array({
        static_cast<std::int64_t>(row.target.id),
        row.target.file,
        static_cast<int>(row.target.state),
        row.attempt.value_or(std::string{}),
        static_cast<std::int64_t>(row.version.value_or(0)),
        row.recording,
        row.edit,
        toB64(row.observedBasis),
        row.difference ? toB64(row.difference->basis) : std::string{},
    });
    return sha256HexQ(muzaiten::native::dumpJsonSafe(identity));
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

Json ratingReviewRowJson(const muzaiten::domain::RatingReviewRow &row)
{
    return Json{
        {"id", static_cast<std::int64_t>(row.target.id)},
        {"token", jsonqt::jstr(reviewToken(row))},
        {"path", row.path},
        {"file", row.target.file},
        {"recording", row.recording},
        {"title", jsonqt::jstr(row.title)},
        {"observation", jsonqt::jstr(row.observation)},
        {"binding", jsonqt::jstr(row.binding)},
        {"intended_fields", jsonqt::jstr(row.intendedFields)},
        {"intended_rating", row.intended ? Json(*row.intended) : Json(nullptr)},
        {"observed_rating", row.observed ? Json(*row.observed) : Json(nullptr)},
        {"observed_missing", row.observedMissing},
        {"can_apply", canResolveRatingRow(row, true)},
        {"can_keep_file", canResolveRatingRow(row, false)},
    };
}


} // namespace

bool RuntimeIpcV2::parseTracksOrPathsArg(const Json &args, QVector<Track> &out, QString &errOut) const
{
    if (const Json *tracksVal = jsonqt::findField(args, "tracks"); tracksVal && tracksVal->is_array()) {
        for (const auto &item : *tracksVal) {
            if (!item.is_object()) {
                errOut = QStringLiteral("Each track entry must be an object");
                return false;
            }
            Track t;
            t.path = jsonqt::qstr(item, "path").toStdString();
            if (t.path.empty()) {
                errOut = QStringLiteral("Track entry requires a non-empty \"path\"");
                return false;
            }
            t.title = jsonqt::qstr(item, "title").toStdString();
            if (t.title.empty()) t.title = completeBaseNameQ(QString::fromStdString(t.path)).toStdString();
            t.artistName = jsonqt::qstr(item, "artist").toStdString();
            t.albumTitle = jsonqt::qstr(item, "album").toStdString();
            t.durationMs = static_cast<qint64>(jsonqt::doubleField(item, "duration_ms", 0.0));
            t.queueOccurrenceId = jsonqt::qstr(item, "occurrence_id").toStdString();
            t.extensionConnectionId = jsonqt::qstr(item, "extension_connection_id").toStdString();
            out.push_back(std::move(t));
        }
        return true;
    }
    if (const Json *pathsVal = jsonqt::findField(args, "paths"); pathsVal && pathsVal->is_array()) {
        const auto sources = m_core.radioSources();
        for (const auto &item : *pathsVal) {
            const QString p = jsonqt::qstrVal(item);
            if (p.isEmpty()) continue;
            const std::string pStd = p.toStdString();
            if (isExtensionMedia(pStd)) {
                if (!MediaRef::fromUri(pStd)) {
                    errOut = QStringLiteral("A requested queue file is unavailable");
                    return false;
                }
                Track t;
                t.path = pStd;
                out.push_back(std::move(t));
                continue;
            }
            Track t = m_core.ipcPathTrack(sources, p);
            if (t.path.empty() && !m_core.m_selectedHistory && pathExistsQ(p)) {
                t.path = absoluteFilePathQ(p).toStdString();
                t.title = completeBaseNameQ(QString::fromStdString(t.path)).toStdString();
            }
            if (!t.path.empty()) out.push_back(std::move(t));
        }
        return true;
    }
    errOut = QStringLiteral("Expected \"tracks\" or \"paths\" array");
    return false;
}

Json RuntimeIpcV2::handleQueuePlayNext(const Json &args, const QString &effectiveActor)
{
    const Json *ephemeralArg = jsonqt::findField(args, "ephemeral");
    if (ephemeralArg && !ephemeralArg->is_boolean()) {
        return makeError(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
    }
    const bool ephemeral = ephemeralArg ? ephemeralArg->get<bool>() : false;
    const auto commitPlayNext = [this, ephemeral, effectiveActor](QVector<Track> tracks) -> Json {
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
        Json addedIds = Json::array();
        if (ephemeral && m_core.m_queueSession) {
            addedIds = jsonqt::toJsonStringArray(m_core.m_queueSession->enqueueEphemeral(tracks, true, effectiveActor));
        } else {
            m_core.m_player->playTracksNext(std::vector<Track>(tracks.begin(), tracks.end()), effectiveActor.toStdString());
            const auto &q = m_core.m_player->queue();
            const int actuallyAdded = std::max(0, static_cast<int>(q.size()) - beforeSize);
            for (int i = insertPos; i < std::min<int>(insertPos + actuallyAdded, static_cast<int>(q.size())); ++i) {
                addedIds.push_back(jsonqt::jstr(q.at(static_cast<std::size_t>(i)).queueOccurrenceId));
            }
        }
        m_core.scheduleExtensionQueueBackfill();
        return Json{
            {"status", m_core.ipcStatus()},
            {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
            {"added", static_cast<int>(addedIds.size())},
            {"occurrence_ids", std::move(addedIds)},
            {"play_next_insert_index", m_core.m_player->playNextInsertIndex()},
            {"undo_depth", m_core.m_player->undoDepthForActor(effectiveActor.toStdString())},
        };
    };

    if (!m_core.m_selectedHistory) {
        QVector<Track> tracks;
        QString err;
        if (!parseTracksOrPathsArg(args, tracks, err)) return makeError(err);
        if (tracks.isEmpty()) return makeError(QStringLiteral("No tracks supplied"));
        return commitPlayNext(std::move(tracks));
    }

    if (jsonqt::hasField(args, "tracks") && jsonqt::hasField(args, "paths")) {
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
        if (!ov.title.isEmpty()) base.title = ov.title.toStdString();
        if (!ov.artist.isEmpty()) base.artistName = ov.artist.toStdString();
        if (!ov.album.isEmpty()) base.albumTitle = ov.album.toStdString();
        if (ov.durationMs) base.durationMs = *ov.durationMs;
        if (!ov.occurrenceId.isEmpty()) base.queueOccurrenceId = ov.occurrenceId.toStdString();
        if (!ov.extensionConnectionId.isEmpty()) base.extensionConnectionId = ov.extensionConnectionId.toStdString();
        return base;
    };

    const auto sources = m_core.radioSources();
    QVector<std::optional<Track>> resolved;
    QHash<qsizetype, RawTrackOverrides> overridesBySlot;
    QStringList unmanagedPaths;
    QHash<QString, QVector<qsizetype>> unmanagedSlots;

    if (const Json *tracksVal = jsonqt::findField(args, "tracks"); tracksVal && tracksVal->is_array()) {
        for (const auto &item : *tracksVal) {
            if (!item.is_object()) return makeError(QStringLiteral("Each track entry must be an object"));
            const QString path = jsonqt::qstr(item, "path");
            if (path.isEmpty()) return makeError(QStringLiteral("Track entry requires a non-empty \"path\""));
            RawTrackOverrides ov;
            ov.title = jsonqt::qstr(item, "title");
            ov.artist = jsonqt::qstr(item, "artist");
            ov.album = jsonqt::qstr(item, "album");
            if (jsonqt::hasField(item, "duration_ms")) {
                ov.durationMs = static_cast<qint64>(jsonqt::doubleField(item, "duration_ms", 0.0));
            }
            ov.occurrenceId = jsonqt::qstr(item, "occurrence_id");
            ov.extensionConnectionId = jsonqt::qstr(item, "extension_connection_id");

            const std::string pathStd = path.toStdString();
            if (isExtensionMedia(pathStd)) {
                if (!MediaRef::fromUri(pathStd)) {
                    return makeError(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t;
                t.path = pathStd;
                t.title = (ov.title.isEmpty() ? completeBaseNameQ(path) : ov.title).toStdString();
                t.artistName = ov.artist.toStdString();
                t.albumTitle = ov.album.toStdString();
                t.durationMs = ov.durationMs.value_or(0);
                t.queueOccurrenceId = ov.occurrenceId.toStdString();
                t.extensionConnectionId = ov.extensionConnectionId.toStdString();
                resolved.push_back(std::move(t));
                continue;
            }
            if (path.contains(QChar::Null) || TrackJson::publicPath(pathStd) != pathStd
                || !pathIsFileQ(path) || !pathIsReadableQ(path)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            Track known = m_core.ipcPathTrack(sources, path);
            if (!known.path.empty()) {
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
    } else if (const Json *pathsVal = jsonqt::findField(args, "paths"); pathsVal && pathsVal->is_array()) {
        for (const auto &item : *pathsVal) {
            const QString p = jsonqt::qstrVal(item);
            if (p.isEmpty() || p.contains(QChar::Null)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            const std::string pStd = p.toStdString();
            if (isExtensionMedia(pStd)) {
                if (!MediaRef::fromUri(pStd)) {
                    return makeError(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t;
                t.path = pStd;
                resolved.push_back(std::move(t));
                continue;
            }
            if (TrackJson::publicPath(pStd) != pStd || !pathIsFileQ(p) || !pathIsReadableQ(p)) {
                return makeError(QStringLiteral("A requested queue file is unavailable"));
            }
            Track known = m_core.ipcPathTrack(sources, p);
            if (!known.path.empty()) {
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
            if (m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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
                        && !admitted.items[k].track->path.empty();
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
                    if (!slot || slot->path.empty()) {
                        deferred(makeError(QStringLiteral("A requested queue file is unavailable")));
                        return;
                    }
                    merged.push_back(std::move(*slot));
                }
                deferred(commitPlayNext(std::move(merged)));
            },
            [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
        return Json::object();
    }

    QVector<Track> tracks;
    tracks.reserve(resolved.size());
    for (auto &slot : resolved) {
        if (slot && !slot->path.empty()) tracks.push_back(std::move(*slot));
    }
    return commitPlayNext(std::move(tracks));
}

Json RuntimeIpcV2::handleQueueDeduplicate(const QString &effectiveActor)
{
    const int removed = m_core.m_player->deduplicateQueue(effectiveActor.toStdString());
    return Json{
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
        {"removed", removed},
        {"undo_depth", m_core.m_player->undoDepthForActor(effectiveActor.toStdString())},
    };
}

Json RuntimeIpcV2::handleQueueCollapsePlayNext()
{
    m_core.m_player->collapsePlayNext();
    return Json{
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
        {"play_next_insert_index", m_core.m_player->playNextInsertIndex()},
    };
}

Json RuntimeIpcV2::handleQueueSetAutoplay(const Json &args)
{
    const Json *enabledVal = jsonqt::findField(args, "enabled");
    if (!enabledVal || !enabledVal->is_boolean()) {
        return makeError(QStringLiteral("queue-set-autoplay needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    m_core.setQueueAutoplay(enabledVal->get<bool>());
    return Json{
        {"enabled", m_core.queueAutoplay()},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueueSetAutoplaySource(const Json &args)
{
    const Json *sourceVal = jsonqt::findField(args, "source");
    if (!sourceVal || !sourceVal->is_string()) {
        return makeError(QStringLiteral("queue-set-autoplay-source needs string \"source\""),
                         QStringLiteral("invalid-request"));
    }
    QString err;
    if (!m_core.setQueueAutoplaySource(jsonqt::qstrVal(*sourceVal), &err)) {
        return makeError(err.isEmpty() ? QStringLiteral("Invalid Autoplay source") : err,
                         QStringLiteral("invalid-request"));
    }
    return Json{
        {"source", jsonqt::jstr(m_core.queueAutoplayPreference())},
        {"queue_autoplay_preference", jsonqt::jstr(m_core.queueAutoplayPreference())},
        {"queue_autoplay_source", jsonqt::jstr(m_core.queueAutoplaySource())},
        {"queue_autoplay_source_id", jsonqt::jstr(m_core.queueAutoplaySourceId())},
        {"queue_autoplay_label", jsonqt::jstr(m_core.queueAutoplayLabel())},
        {"queue_autoplay_reason", jsonqt::jstr(m_core.queueAutoplayReason())},
        {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueuePlayConfig(const Json &args)
{
    if (!m_core.m_state) return makeError(QStringLiteral("Runtime settings are unavailable"));
    const Json *itemsVal = jsonqt::findField(args, "items");
    const Json *collectionsVal = jsonqt::findField(args, "collections");
    const auto parseMode = [](const Json &val, QString &out) -> bool {
        if (!val.is_string()) return false;
        const QString norm = jsonqt::qstrVal(val).trimmed().toLower();
        if (norm != QLatin1String("append") && norm != QLatin1String("replace")) return false;
        out = norm;
        return true;
    };
    QString newItems;
    QString newCollections;
    if (itemsVal && !parseMode(*itemsVal, newItems)) {
        return makeError(QStringLiteral("items must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (collectionsVal && !parseMode(*collectionsVal, newCollections)) {
        return makeError(QStringLiteral("collections must be \"append\" or \"replace\""),
                         QStringLiteral("invalid-request"));
    }
    if (itemsVal) {
        m_core.m_state->setSetting("queue.play.items", newItems.toStdString());
    }
    if (collectionsVal) {
        m_core.m_state->setSetting("queue.play.collections", newCollections.toStdString());
    }
    const Json cfg = m_core.queuePlayConfigJson();
    if (itemsVal || collectionsVal) {
        publishDomainEvent(QStringLiteral("queue"), {QStringLiteral("queue_play_config")},
                           Json{{"queue_play_config", cfg}});
    }
    return Json{
        {"queue_play_config", cfg},
        {"items", jsonqt::fieldValue(cfg, "items")},
        {"collections", jsonqt::fieldValue(cfg, "collections")},
    };
}

Json RuntimeIpcV2::handleQueueSetLiveMirror(const Json &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    const Json *enabledVal = jsonqt::findField(args, "enabled");
    if (!enabledVal || !enabledVal->is_boolean()) {
        return makeError(QStringLiteral("queue-set-live-mirror needs boolean \"enabled\""),
                         QStringLiteral("invalid-request"));
    }
    const bool enabled = enabledVal->get<bool>();
    m_core.m_queueSession->setPlaylistSyncMode(enabled ? PlaylistSyncMode::LiveMirror : PlaylistSyncMode::Staged);
    return Json{
        {"enabled", m_core.m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleQueueLoadMore(const Json &args)
{
    const Json *pagingVal = jsonqt::findField(args, "paging");
    if (pagingVal && !pagingVal->is_boolean())
        return makeError(QStringLiteral("paging must be a boolean"), QStringLiteral("invalid-request"));
    if (!(pagingVal && pagingVal->get<bool>()) || m_core.queueContinuationKind() == QLatin1String("finite")) {
        m_core.requestMoreDynamicQueueTracks();
    }
    return Json{
        {"queue_continuation_kind", jsonqt::jstr(m_core.queueContinuationKind())},
        {"queue_can_generate", m_core.queueCanGenerate()},
        {"queue_autoplay_source", jsonqt::jstr(m_core.queueAutoplaySource())},
        {"queue_autoplay_source_id", jsonqt::jstr(m_core.queueAutoplaySourceId())},
        {"queue_autoplay_preference", jsonqt::jstr(m_core.queueAutoplayPreference())},
        {"queue_autoplay_label", jsonqt::jstr(m_core.queueAutoplayLabel())},
        {"queue_autoplay_reason", jsonqt::jstr(m_core.queueAutoplayReason())},
        {"queue_autoplay_sources", m_core.queueAutoplaySourcesJson()},
        {"queue_autoplay_run", jsonqt::jstr(m_core.queueAutoplayRun())},
        {"queue_generated_start_index", m_core.queueGeneratedStartIndex()},
        {"has_more", m_core.dynamicQueueHasMore()},
        {"loading", m_core.dynamicQueueLoading()},
        {"generated", m_core.dynamicQueueIsGenerated()},
        {"status", m_core.ipcStatus()},
    };
}


Json RuntimeIpcV2::stopAfterStatusJson() const
{
    if (m_core.m_player == nullptr) {
        return Json{
            {"active", false},
            {"mode", "off"},
            {"kind", "none"},
            {"remaining", 0},
            {"remaining_tracks", 0},
            {"remaining_ms", 0},
            {"status", m_core.ipcStatus()},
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
    return Json{
        {"active", sa.mode != PlayerCore::StopAfterMode::None},
        {"mode", jsonqt::jstr(mode)},
        {"kind", jsonqt::jstr(kind)},
        {"remaining", remaining},
        {"remaining_tracks", sa.remainingCompletions},
        {"remaining_ms", static_cast<std::int64_t>(sa.remainingMs)},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handlePlaybackSpectrum(const Json &args)
{
    const auto unavailable = [] { return Json{{"available", false}}; };
    const auto *player = m_core.m_player;
    const auto occurrence = jsonqt::qstr(args, "occurrence_id");
    const auto instance = jsonqt::qstr(args, "play_instance_id");
    if (!player || !player->backend() || occurrence.isEmpty() || instance.isEmpty()
        || occurrence != player->currentOccurrenceId() || occurrence != player->playInstanceOccurrenceId()
        || instance != player->playInstanceId() || player->timebaseSnapshot().rate <= 0
        || player->backend()->state() != PlaybackBackend::State::Playing) {
        return unavailable();
    }

    const auto frame = player->backend()->audioAnalysis();
    if (!frame.available || !frame.sequence) return unavailable();

    // Four decimal places bound the JSON payload without losing visible movement.
    Json bands = Json::array();
    for (float band : frame.bands) bands.push_back(std::round(band * 10000.0) / 10000.0);
    return Json{
        {"available", true},
        {"occurrence_id", jsonqt::jstr(occurrence)},
        {"play_instance_id", jsonqt::jstr(instance)},
        {"sequence", static_cast<std::int64_t>(frame.sequence)},
        {"bands", std::move(bands)},
        {"level", frame.level},
        {"peak", frame.peak},
    };
}

Json RuntimeIpcV2::handleStopAfterStatus()
{
    return stopAfterStatusJson();
}

Json RuntimeIpcV2::handleStopAfterSet(const Json &args)
{
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }
    const bool hasMode = jsonqt::hasField(args, "mode") && !jsonqt::qstr(args, "mode").trimmed().isEmpty();
    const QString mode = hasMode
        ? jsonqt::qstr(args, "mode").trimmed().toLower()
        : jsonqt::qstr(args, "kind").trimmed().toLower();

    if (mode.isEmpty() || mode == QLatin1String("off") || mode == QLatin1String("none")) {
        m_core.m_player->cancelStopAfter();
        m_stopAfterModeLabel = QStringLiteral("off");
    } else if (mode == QLatin1String("current")) {
        m_core.m_player->armStopAfterCompletions(1);
        m_stopAfterModeLabel = QStringLiteral("current");
    } else if (mode == QLatin1String("count") || mode == QLatin1String("completions")) {
        const int value = jsonqt::hasField(args, "count")
            ? jsonqt::intField(args, "count", 0)
            : jsonqt::intField(args, "value", 0);
        if (value <= 0) {
            return makeError(QStringLiteral("stop-after-set requires a positive \"count\" or \"value\""),
                             QStringLiteral("invalid-request"));
        }
        m_core.m_player->armStopAfterCompletions(value);
        m_stopAfterModeLabel = QStringLiteral("count");
    } else if (mode == QLatin1String("album")) {
        const auto &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingInAlbum = 1;
        if (idx >= 0 && static_cast<std::size_t>(idx) < queue.size()) {
            const Track &cur = queue.at(static_cast<std::size_t>(idx));
            remainingInAlbum = 1;
            for (int i = idx + 1; static_cast<std::size_t>(i) < queue.size(); ++i) {
                const Track &next = queue.at(static_cast<std::size_t>(i));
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
        const auto &queue = m_core.m_player->queue();
        const int idx = m_core.m_player->queueIndex();
        int remainingToEnd = 1;
        if (!queue.empty()) {
            remainingToEnd = idx >= 0 && static_cast<std::size_t>(idx) < queue.size()
                ? static_cast<int>(queue.size()) - idx
                : static_cast<int>(queue.size());
        }
        m_core.m_player->armStopAfterCompletions(std::max(1, remainingToEnd));
        m_stopAfterModeLabel = QStringLiteral("end");
    } else if (mode == QLatin1String("minutes")) {
        const int value = jsonqt::hasField(args, "minutes")
            ? jsonqt::intField(args, "minutes", 0)
            : (jsonqt::hasField(args, "value")
                   ? jsonqt::intField(args, "value", 0)
                   : jsonqt::intField(args, "count", 0));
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

Json RuntimeIpcV2::audioProfileJson(const QVector<AudioDeviceControl::DeviceState> &directDevices) const
{
    const PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();
    const bool exclusive = profile.mode == "bit-perfect";

    const std::string sharedSink = exclusive
        ? (profile.sharedSink.empty() ? std::string("auto") : profile.sharedSink)
        : (profile.sink.empty() ? std::string("auto") : profile.sink);
    const std::vector<OutputEndpoint> endpoints = m_core.m_playback != nullptr
        ? m_core.m_playback->sharedEndpoints(sharedSink)
        : std::vector<OutputEndpoint>{};

    Json devicesArr = Json::array();
    QSet<QString> seenIds;

    const bool defaultActive = !exclusive && profile.sharedEndpoint.empty();
    devicesArr.push_back(Json{
        {"id", "default"},
        {"name", "System default"},
        {"active", defaultActive},
        {"description", "Follow desktop audio session manager"},
        {"kind", "shared"},
    });
    seenIds.insert(QStringLiteral("default"));

    for (const OutputEndpoint &ep : endpoints) {
        const QString epName = QString::fromStdString(ep.name);
        if (epName.isEmpty() || seenIds.contains(epName)) continue;
        seenIds.insert(epName);
        devicesArr.push_back(Json{
            {"id", ep.name},
            {"name", ep.label.empty() ? ep.name : ep.label},
            {"active", !exclusive && profile.sharedEndpoint == ep.name},
            {"description", ep.name},
            {"kind", "shared"},
        });
    }

    if (!directDevices.isEmpty()) {
        for (const AudioDeviceControl::DeviceState &dev : directDevices) {
            const QString id = QString::fromStdString(!dev.stableId.empty() ? dev.stableId : dev.hwPath);
            if (id.isEmpty() || seenIds.contains(id)) continue;
            seenIds.insert(id);
            const bool isActive = exclusive
                && ((!profile.deviceId.empty() && profile.deviceId == dev.stableId)
                    || (!profile.device.empty() && profile.device == dev.hwPath));
            const QString label = QString::fromStdString(!dev.description.empty() ? dev.description : dev.hwPath);
            QString desc = QString::fromStdString(dev.hwPath);
            if (dev.heldByPipeWire()) {
                desc += QStringLiteral(" (held by PipeWire)");
            }
            devicesArr.push_back(Json{
                {"id", jsonqt::jstr(id)},
                {"hw_path", dev.hwPath},
                {"name", jsonqt::jstr(label)},
                {"active", isActive},
                {"description", jsonqt::jstr(desc)},
                {"kind", "direct"},
                {"held_by_pipewire", dev.heldByPipeWire()},
            });
        }
    } else {
        for (const auto &[name, hw] : enumerateAlsaCardsFallback()) {
            if (hw.isEmpty() || seenIds.contains(hw)) continue;
            seenIds.insert(hw);
            const bool isActive = exclusive && profile.device == hw.toStdString();
            devicesArr.push_back(Json{
                {"id", jsonqt::jstr(hw)},
                {"hw_path", jsonqt::jstr(hw)},
                {"name", jsonqt::jstr(name.isEmpty() ? hw : name)},
                {"active", isActive},
                {"description", jsonqt::jstr(QStringLiteral("ALSA direct (%1)").arg(hw))},
                {"kind", "direct"},
            });
        }
    }

    QString activeDevice = QStringLiteral("default");
    if (exclusive) {
        if (!profile.deviceId.empty()) activeDevice = QString::fromStdString(profile.deviceId);
        else if (!profile.device.empty()) activeDevice = QString::fromStdString(profile.device);
    } else if (!profile.sharedEndpoint.empty()) {
        activeDevice = QString::fromStdString(profile.sharedEndpoint);
    }

    const int resampleRate = m_core.m_database != nullptr
        ? std::max(0, QString::fromStdString(m_core.m_database->setting("playback.resampleRate", "0")).toInt())
        : 0;
    const int bufferMs = m_core.m_database != nullptr
        ? std::max(10, QString::fromStdString(m_core.m_database->setting("playback.bufferMs", "200")).toInt())
        : 200;
    QString replayGainMode = m_core.m_database != nullptr
        ? QString::fromStdString(m_core.m_database->setting("playback.replayGainMode")).trimmed().toLower()
        : QString{};
    if (replayGainMode.isEmpty()) {
        replayGainMode = profile.replayGain ? QStringLiteral("track") : QStringLiteral("off");
    }
    const double replayGainPreampDb = m_core.m_database != nullptr
        ? QString::fromStdString(m_core.m_database->setting("playback.replayGainPreampDb", "0.0")).toDouble()
        : 0.0;
    const int crossfadeMs = m_core.m_database != nullptr
        ? std::max(0, QString::fromStdString(m_core.m_database->setting("playback.crossfadeMs", "0")).toInt())
        : 0;
    const bool gapless = m_core.m_database == nullptr
        || m_core.m_database->setting("playback.gapless", "1") != "0";
    QString dsdMode = m_core.m_database != nullptr
        ? QString::fromStdString(m_core.m_database->setting("playback.dsdMode", "pcm")).trimmed().toLower()
        : QStringLiteral("pcm");
    if (dsdMode.isEmpty()) dsdMode = QStringLiteral("pcm");

    const OutputStatus outStatus = m_core.m_playback != nullptr ? m_core.m_playback->outputStatus() : OutputStatus{};
    const auto dsdCap = m_core.m_playback != nullptr ? m_core.m_playback->dsdSupport() : PlaybackBackend::DsdSupport{};
    const bool endpointsSupported = m_core.m_playback != nullptr && m_core.m_playback->supportsSharedEndpoint();
    const bool canReleaseDevice = m_core.m_output != nullptr && m_core.m_output->canReleaseOutputDevice();

    const auto namedEndpoint = [](const std::string &label, const std::string &name) {
        return QString::fromStdString(label.empty() ? name : label);
    };
    QStringList statusLines;
    if (outStatus.route == OutputStatus::Route::Direct) {
        statusLines << QStringLiteral("Playing directly to an ALSA device.");
    } else {
        QString tr = QStringLiteral("Using %1").arg(outStatus.transport.empty()
                                                        ? QStringLiteral("no transport")
                                                        : QString::fromStdString(outStatus.transport));
        if (!outStatus.transportNote.empty()) {
            tr += QStringLiteral(" (%1)").arg(QString::fromStdString(outStatus.transportNote));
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
        if (!outStatus.currentEndpoint.empty()) {
            statusLines << QStringLiteral("Now playing to %1.").arg(namedEndpoint(outStatus.currentLabel, outStatus.currentEndpoint));
        }
    }

    return Json{
        {"backend", profile.backend},
        {"mode", profile.mode},
        {"sink", profile.sink},
        {"shared_sink", sharedSink},
        {"shared_endpoint", profile.sharedEndpoint},
        {"shared_endpoint_label", profile.sharedEndpointLabel},
        {"shared_software_volume", profile.sharedSoftwareVolume},
        {"shared_allow_resample", profile.sharedAllowResample},
        {"shared_release_sink_on_pause", profile.sharedReleaseSinkOnPause},
        {"device", profile.device},
        {"device_id", profile.deviceId},
        {"device_label", jsonqt::jstr(profile.deviceLabel)},
        {"devices", std::move(devicesArr)},
        {"active_device", jsonqt::jstr(activeDevice)},
        {"exclusive", exclusive},
        {"resample_rate", resampleRate},
        {"buffer_ms", bufferMs},
        {"replaygain_mode", jsonqt::jstr(replayGainMode)},
        {"replaygain_preamp_db", replayGainPreampDb},
        {"crossfade_ms", crossfadeMs},
        {"gapless", gapless},
        {"dsd_mode", jsonqt::jstr(dsdMode)},
        {"software_volume", profile.softwareVolume},
        {"allow_resample", profile.allowResample},
        {"release_sink_on_pause", profile.releaseSinkOnPause},
        {"read_ahead_mb", profile.readAheadMb},
        {"stream_buffer_mb", profile.streamBufferMb},
        {"auto_release_exclusive", profile.autoReleaseExclusiveDevice},
        {"auto_release_timeout_sec", profile.autoReleaseTimeoutSec},
        {"shared_endpoint_fallback", profile.sharedEndpointFallback},
        {"endpoints_supported", endpointsSupported},
        {"tooling_available", AudioDeviceControl::toolingAvailable()},
        {"can_release_output_device", canReleaseDevice},
        {"route", jsonqt::jstr(outputRouteName(outStatus.route))},
        {"output_transport", jsonqt::jstr(outStatus.transport)},
        {"output_transport_note", jsonqt::jstr(outStatus.transportNote)},
        {"output_preferred_endpoint", jsonqt::jstr(outStatus.preferredEndpoint)},
        {"output_preferred_label", jsonqt::jstr(outStatus.preferredLabel)},
        {"output_current_endpoint", jsonqt::jstr(outStatus.currentEndpoint)},
        {"output_current_label", jsonqt::jstr(outStatus.currentLabel)},
        {"output_status_text", jsonqt::jstr(statusLines.join(QLatin1Char(' ')))},
        {"dsd_native_supported", dsdCap.nativePassthrough},
        {"dsd_pcm_supported", dsdCap.pcmDecode},
    };
}

Json RuntimeIpcV2::handleAudioProfileStatus()
{
    if (!AudioDeviceControl::toolingAvailable()) {
        return audioProfileJson({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return audioProfileJson({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply](const AudioDeviceControl::Snapshot &snap) mutable {
        if (*sharedReply) {
            const auto devs = AudioDeviceControl::enumerate(snap);
            (*sharedReply)(audioProfileJson(QVector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
        }
    });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioProfileSet(const Json &args)
{
    PlaybackProfile profile = m_core.m_output != nullptr
        ? m_core.m_output->profile()
        : m_core.activePlaybackProfile();

    bool exclusive = profile.mode == QLatin1String("bit-perfect");
    if (jsonqt::hasField(args, "exclusive")) {
        exclusive = jsonqt::boolField(args, "exclusive", exclusive);
    } else if (jsonqt::hasField(args, "mode")) {
        const QString mode = jsonqt::qstr(args, "mode").trimmed().toLower();
        if (mode == QLatin1String("bit-perfect") || mode == QLatin1String("exclusive")) {
            exclusive = true;
        } else if (mode == QLatin1String("shared")) {
            exclusive = false;
        } else {
            return makeError(QStringLiteral("audio-profile-set \"mode\" must be shared or bit-perfect"),
                             QStringLiteral("invalid-request"));
        }
    }

    if (jsonqt::hasField(args, "shared_sink") || jsonqt::hasField(args, "sink")) {
        const QString sink = (jsonqt::hasField(args, "shared_sink")
            ? jsonqt::qstr(args, "shared_sink")
            : jsonqt::qstr(args, "sink")).trimmed().toLower();
        if (!sink.isEmpty()) {
            profile.sharedSink = sink.toStdString();
            if (!exclusive) profile.sink = sink.toStdString();
        }
    }
    if (jsonqt::hasField(args, "shared_software_volume") || jsonqt::hasField(args, "software_volume")) {
        const bool swVol = jsonqt::hasField(args, "shared_software_volume")
            ? jsonqt::boolField(args, "shared_software_volume", true)
            : jsonqt::boolField(args, "software_volume", true);
        profile.sharedSoftwareVolume = swVol;
        if (!exclusive) profile.softwareVolume = swVol;
    }
    if (jsonqt::hasField(args, "shared_allow_resample") || jsonqt::hasField(args, "allow_resample")) {
        const bool allowRes = jsonqt::hasField(args, "shared_allow_resample")
            ? jsonqt::boolField(args, "shared_allow_resample", false)
            : jsonqt::boolField(args, "allow_resample", false);
        profile.sharedAllowResample = allowRes;
        if (!exclusive) profile.allowResample = allowRes;
    }
    if (jsonqt::hasField(args, "shared_release_sink_on_pause") || jsonqt::hasField(args, "release_sink_on_pause")) {
        const bool rel = jsonqt::hasField(args, "shared_release_sink_on_pause")
            ? jsonqt::boolField(args, "shared_release_sink_on_pause", true)
            : jsonqt::boolField(args, "release_sink_on_pause", true);
        profile.sharedReleaseSinkOnPause = rel;
        if (!exclusive) profile.releaseSinkOnPause = rel;
    }
    if (jsonqt::hasField(args, "read_ahead_mb")) {
        profile.readAheadMb = std::clamp(jsonqt::intField(args, "read_ahead_mb", profile.readAheadMb), 0, 1024);
    }
    if (jsonqt::hasField(args, "stream_buffer_mb")) {
        profile.streamBufferMb = std::clamp(jsonqt::intField(args, "stream_buffer_mb", profile.streamBufferMb), 4, 512);
    }
    if (jsonqt::hasField(args, "auto_release_exclusive")) {
        profile.autoReleaseExclusiveDevice = jsonqt::boolField(args, "auto_release_exclusive", false);
    }
    if (jsonqt::hasField(args, "auto_release_timeout_sec")) {
        profile.autoReleaseTimeoutSec = std::clamp(jsonqt::intField(args, "auto_release_timeout_sec", 15), 1, 600);
    }
    if (jsonqt::hasField(args, "shared_endpoint_fallback")) {
        profile.sharedEndpointFallback = jsonqt::boolField(args, "shared_endpoint_fallback", false);
    }
    if (jsonqt::hasField(args, "shared_endpoint")) {
        const QString ep = jsonqt::qstr(args, "shared_endpoint").trimmed();
        if (ep.isEmpty() || ep == QLatin1String("default")) {
            profile.sharedEndpoint.clear();
            profile.sharedEndpointLabel.clear();
        } else {
            const std::string epStd = ep.toStdString();
            profile.sharedEndpoint = epStd;
            profile.sharedEndpointLabel = epStd;
            if (m_core.m_playback != nullptr) {
                const std::string qsink = profile.sharedSink.empty() ? std::string("auto") : profile.sharedSink;
                for (const OutputEndpoint &oep : m_core.m_playback->sharedEndpoints(qsink)) {
                    if (oep.name == epStd && !oep.label.empty()) {
                        profile.sharedEndpointLabel = oep.label;
                        break;
                    }
                }
            }
        }
    }

    if (jsonqt::hasField(args, "resample_rate")) {
        const int rate = jsonqt::intField(args, "resample_rate", -1);
        if (rate < 0 || rate > 768000) {
            return makeError(QStringLiteral("audio-profile-set \"resample_rate\" must be between 0 and 768000"),
                             QStringLiteral("invalid-request"));
        }
        profile.sharedAllowResample = rate > 0;
        if (!exclusive) profile.allowResample = rate > 0;
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.resampleRate", std::to_string(rate));
        }
    }
    if (jsonqt::hasField(args, "buffer_ms")) {
        const int bufferMs = jsonqt::intField(args, "buffer_ms", 0);
        if (bufferMs < 10 || bufferMs > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"buffer_ms\" must be between 10 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.bufferMs", std::to_string(bufferMs));
        }
    }
    if (jsonqt::hasField(args, "replaygain_mode")) {
        const QString rg = jsonqt::qstr(args, "replaygain_mode").trimmed().toLower();
        if (rg != QLatin1String("off") && rg != QLatin1String("track")
            && rg != QLatin1String("album") && rg != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_mode\" must be off, track, album, or auto"),
                             QStringLiteral("invalid-request"));
        }
        profile.replayGain = (rg != QLatin1String("off"));
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.replayGainMode", rg.toStdString());
        }
    }
    if (jsonqt::hasField(args, "replaygain_preamp_db")) {
        const double preamp = jsonqt::doubleField(args, "replaygain_preamp_db", 0.0);
        if (!std::isfinite(preamp) || preamp < -24.0 || preamp > 24.0) {
            return makeError(QStringLiteral("audio-profile-set \"replaygain_preamp_db\" must be between -24 and 24"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.replayGainPreampDb", QString::number(preamp, 'f', 2).toStdString());
        }
    }
    if (jsonqt::hasField(args, "crossfade_ms")) {
        const int xfade = jsonqt::intField(args, "crossfade_ms", -1);
        if (xfade < 0 || xfade > 30000) {
            return makeError(QStringLiteral("audio-profile-set \"crossfade_ms\" must be between 0 and 30000"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.crossfadeMs", std::to_string(xfade));
        }
    }
    if (jsonqt::hasField(args, "gapless")) {
        const bool gapless = jsonqt::boolField(args, "gapless", true);
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.gapless", gapless ? "1" : "0");
        }
    }
    if (jsonqt::hasField(args, "dsd_mode")) {
        const QString dsd = jsonqt::qstr(args, "dsd_mode").trimmed().toLower();
        if (dsd != QLatin1String("pcm") && dsd != QLatin1String("native")
            && dsd != QLatin1String("dop") && dsd != QLatin1String("auto")) {
            return makeError(QStringLiteral("audio-profile-set \"dsd_mode\" must be pcm, native, dop, or auto"),
                             QStringLiteral("invalid-request"));
        }
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("playback.dsdMode", dsd.toStdString());
        }
    }

    const QString requestedDevice = jsonqt::hasField(args, "device")
        ? jsonqt::qstr(args, "device").trimmed()
        : (jsonqt::hasField(args, "active_device")
               ? jsonqt::qstr(args, "active_device").trimmed()
               : QString{});
    const QString requestedDirectDevice = jsonqt::hasField(args, "direct_device")
        ? jsonqt::qstr(args, "direct_device").trimmed()
        : QString{};

    auto applyAndRespond = [this, profile, exclusive, requestedDevice, requestedDirectDevice](
                               const QVector<AudioDeviceControl::DeviceState> &directDevices) mutable -> Json {
        const QString directTarget = !requestedDirectDevice.isEmpty()
            ? requestedDirectDevice
            : (exclusive ? requestedDevice : QString{});
        if (!directTarget.isEmpty() && directTarget != QLatin1String("default")) {
            const std::string directTargetStd = directTarget.toStdString();
            bool matched = false;
            for (const AudioDeviceControl::DeviceState &dev : directDevices) {
                if ((!dev.stableId.empty() && dev.stableId == directTargetStd)
                    || dev.hwPath == directTargetStd) {
                    profile.deviceId = dev.stableId;
                    profile.device = dev.hwPath;
                    profile.deviceLabel = dev.description;
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                profile.device = directTargetStd;
                profile.deviceId = directTarget.startsWith(QLatin1String("hw:")) ? std::string{} : directTargetStd;
                profile.deviceLabel = directTargetStd;
            }
        }
        if (exclusive) {
            profile.mode = "bit-perfect";
            profile.sink = "alsa";
            profile.softwareVolume = false;
            profile.allowResample = false;
            profile.releaseSinkOnPause = true;
        } else {
            profile = profile.toSharedMode();
            if (requestedDevice == QLatin1String("default")) {
                profile.sharedEndpoint.clear();
                profile.sharedEndpointLabel.clear();
            } else if (!requestedDevice.isEmpty()) {
                const std::string reqDevStd = requestedDevice.toStdString();
                profile.sharedEndpoint = reqDevStd;
                profile.sharedEndpointLabel = reqDevStd;
                if (m_core.m_playback != nullptr) {
                    for (const OutputEndpoint &ep : m_core.m_playback->sharedEndpoints(profile.sink)) {
                        if (ep.name == reqDevStd && !ep.label.empty()) {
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
                           Json{{"status", m_core.ipcStatus()}});
        return audioProfileJson(directDevices);
    };

    if (!AudioDeviceControl::toolingAvailable()) {
        return applyAndRespond({});
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return applyAndRespond({});
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(
        ctx->token(), [ctx, sharedReply, applyAndRespond = std::move(applyAndRespond)](
                 const AudioDeviceControl::Snapshot &snap) mutable {
            const auto devs = AudioDeviceControl::enumerate(snap);
            const Json out = applyAndRespond(QVector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end()));
            if (*sharedReply) (*sharedReply)(out);
        });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioDeviceTakeover(const Json &args)
{
    const QString target = jsonqt::qstr(args, "device").trimmed();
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
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Audio device takeover cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const std::string targetStd = target.toStdString();
        const auto dev = AudioDeviceControl::findSelected(snap, targetStd, targetStd);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        std::string err;
        if (!AudioDeviceControl::takeOver(*dev, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? QStringLiteral("Could not take over audio device.") : QString::fromStdString(err), QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           Json{{"status", m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) {
                const auto devs = AudioDeviceControl::enumerate(snap2);
                (*sharedReply)(audioProfileJson(QVector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
            }
        });
    });
    return Json::object();
}

Json RuntimeIpcV2::handleAudioDeviceRelease(const Json &args)
{
    const QString target = jsonqt::qstr(args, "device").trimmed();
    if (target.isEmpty()) {
        if (m_core.m_output != nullptr) {
            m_core.m_output->releaseHeldOutputDevice();
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           Json{{"status", m_core.ipcStatus()}});
        return handleAudioProfileStatus();
    }
    if (!AudioDeviceControl::toolingAvailable()) {
        return makeError(QStringLiteral("PipeWire device release tooling is unavailable."),
                         QStringLiteral("unavailable"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Audio device release cannot run synchronously."),
                         QStringLiteral("busy"));
    }
    auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    AudioDeviceControl::readSnapshot(ctx->token(), [this, ctx, sharedReply, target](const AudioDeviceControl::Snapshot &snap) mutable {
        const std::string targetStd = target.toStdString();
        const auto dev = AudioDeviceControl::findSelected(snap, targetStd, targetStd);
        if (!dev) {
            if (*sharedReply) (*sharedReply)(makeError(QStringLiteral("The selected audio device is unavailable."), QStringLiteral("not-found")));
            return;
        }
        std::string err;
        if (!AudioDeviceControl::release(*dev, -1, &err)) {
            if (*sharedReply) (*sharedReply)(makeError(err.empty() ? QStringLiteral("Could not release audio device.") : QString::fromStdString(err), QStringLiteral("device-error")));
            return;
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("audio_profile")},
                           Json{{"status", m_core.ipcStatus()}});
        auto ctx2 = std::make_shared<muzaiten::native::AliveGuard>();
        AudioDeviceControl::readSnapshot(ctx2->token(), [this, ctx2, sharedReply](const AudioDeviceControl::Snapshot &snap2) mutable {
            if (*sharedReply) {
                const auto devs = AudioDeviceControl::enumerate(snap2);
                (*sharedReply)(audioProfileJson(QVector<AudioDeviceControl::DeviceState>(devs.begin(), devs.end())));
            }
        });
    });
    return Json::object();
}

Json RuntimeIpcV2::handlePlaybackResumeStatus()
{
    Json saved = Json::object();
    if (m_core.m_state != nullptr) {
        saved = jsonqt::parseJsonObject(QByteArray::fromStdString(m_core.m_state->setting("playback.state"))).value_or(Json::object());
    }
    const int queueIndex = jsonqt::intField(saved, "queueIndex", -1);
    const QString trackPath = jsonqt::qstr(saved, "trackPath");
    const std::string trackPathStd = trackPath.toStdString();
    const QString state = jsonqt::qstr(saved, "state");
    const Json *posVal = jsonqt::findField(saved, "positionMs");
    const qint64 positionMs = (posVal && posVal->is_string())
        ? jsonqt::qstrVal(*posVal).toLongLong()
        : jsonqt::int64Field(saved, "positionMs", 0);
    const qint64 savedAt = jsonqt::int64Field(saved, "savedAt", 0);
    const bool available = !trackPath.isEmpty()
        && (state == QLatin1String("playing") || state == QLatin1String("paused"));

    Track resolved;
    if (!trackPath.isEmpty()) {
        if (m_core.m_player != nullptr) {
            const auto &q = m_core.m_player->queue();
            if (queueIndex >= 0 && static_cast<std::size_t>(queueIndex) < q.size()
                && q.at(static_cast<std::size_t>(queueIndex)).path == trackPathStd) {
                resolved = q.at(static_cast<std::size_t>(queueIndex));
            } else {
                for (const Track &t : q) {
                    if (t.path == trackPathStd) {
                        resolved = t;
                        break;
                    }
                }
            }
        }
        if (resolved.path.empty() && m_core.m_database != nullptr) {
            resolved = m_core.m_database->trackForPath(trackPathStd);
        }
        if (resolved.path.empty()) {
            resolved.path = trackPathStd;
            resolved.filename = fileNameQ(trackPath).toStdString();
            resolved.title = completeBaseNameQ(trackPath).toStdString();
        }
    }

    const std::string titleDisplay = resolved.title.empty() && !resolved.path.empty()
        ? resolved.filename
        : resolved.title;
    return Json{
        {"available", available},
        {"path", TrackJson::publicPath(trackPathStd)},
        {"title", titleDisplay},
        {"artist", resolved.artistName},
        {"album", resolved.albumTitle},
        {"position_sec", static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {"duration_sec", static_cast<double>(std::max<qint64>(0, resolved.durationMs)) / 1000.0},
        {"position_ms", static_cast<std::int64_t>(std::max<qint64>(0, positionMs))},
        {"duration_ms", static_cast<std::int64_t>(std::max<qint64>(0, resolved.durationMs))},
        {"queue_index", queueIndex},
        {"state", jsonqt::jstr(state)},
        {"saved_at", static_cast<std::int64_t>(savedAt)},
        {"save_position", m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->savePositionEnabled()},
        {"restore_state", m_core.m_playbackStateKeeper == nullptr || m_core.m_playbackStateKeeper->restoreStateEnabled()},
        {"saved_queue_unlimited", m_core.m_queueSession && m_core.m_queueSession->savedQueueUnlimitedSetting()},
        {"radio_saved_queue_unlimited", m_core.m_queueSession && m_core.m_queueSession->radioSavedQueueUnlimitedSetting()},
        {"saved_queue_limit", m_core.m_state ? QString::fromStdString(m_core.m_state->setting(
            "queue.savedQueueLimit", "15")).toInt() : 15},
        {"radio_saved_queue_limit", m_core.m_state ? QString::fromStdString(m_core.m_state->setting(
            "queue.radioSavedQueueLimit", "15")).toInt() : 15},
    };
}

Json RuntimeIpcV2::handlePlaybackResumeApply(const Json &args)
{
    const QString action = jsonqt::qstr(args, "action").trimmed().toLower();
    if (action != QLatin1String("resume") && action != QLatin1String("dismiss") && action != QLatin1String("settings")) {
        return makeError(QStringLiteral("playback-resume-apply requires \"action\" of resume, dismiss, or settings"),
                         QStringLiteral("invalid-request"));
    }

    const auto applyLimit = [&](std::string_view key, const Json &current) {
        return jsonqt::intField(args, key, jsonqt::intField(current, key));
    };
    constexpr std::string_view regularLimit = "saved_queue_limit";
    constexpr std::string_view radioLimit = "radio_saved_queue_limit";
    constexpr std::string_view regularUnlimited = "saved_queue_unlimited";
    constexpr std::string_view radioUnlimited = "radio_saved_queue_unlimited";
    const bool changesLimits = jsonqt::hasField(args, regularLimit) || jsonqt::hasField(args, radioLimit)
        || jsonqt::hasField(args, regularUnlimited) || jsonqt::hasField(args, radioUnlimited);
    if (changesLimits) {
        for (const auto key : {regularLimit, radioLimit}) {
            if (jsonqt::hasField(args, key) && (jsonqt::intField(args, key, -1) < 1 || jsonqt::intField(args, key, -1) > 10000)) {
                return makeError(QStringLiteral("Queue snapshot limits must be integers from 1 to 10000"),
                                 QStringLiteral("invalid-request"));
            }
        }
        for (const auto key : {regularUnlimited, radioUnlimited}) {
            const Json *v = jsonqt::findField(args, key);
            if (v && !v->is_boolean()) {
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
            jsonqt::boolField(args, regularUnlimited, jsonqt::boolField(current, regularUnlimited)),
            jsonqt::boolField(args, radioUnlimited, jsonqt::boolField(current, radioUnlimited)),
            applyLimit(regularLimit, current), applyLimit(radioLimit, current));
    }
    if (m_core.m_playbackStateKeeper != nullptr
        && (jsonqt::hasField(args, "save_position") || jsonqt::hasField(args, "restore_state"))) {
        const bool savePos = jsonqt::hasField(args, "save_position")
            ? jsonqt::boolField(args, "save_position", m_core.m_playbackStateKeeper->savePositionEnabled())
            : m_core.m_playbackStateKeeper->savePositionEnabled();
        const bool restoreState = jsonqt::hasField(args, "restore_state")
            ? jsonqt::boolField(args, "restore_state", m_core.m_playbackStateKeeper->restoreStateEnabled())
            : m_core.m_playbackStateKeeper->restoreStateEnabled();
        m_core.m_playbackStateKeeper->setResumeSettings(savePos, restoreState);
    }

    if (action == QLatin1String("settings")) {
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        Json out = handlePlaybackResumeStatus();
        out["action"] = "settings";
        out["message"] = "Playback resume settings saved.";
        return out;
    }

    if (action == QLatin1String("dismiss")) {
        if (m_core.m_playbackStateKeeper != nullptr) {
            m_core.m_playbackStateKeeper->invalidateResume();
        }
        if (m_core.m_state != nullptr) {
            m_core.m_state->removeSetting("playback.state");
        }
        publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
        return Json{
            {"action", "dismiss"},
            {"available", false},
        };
    }

    // action == "resume"
    Json saved = Json::object();
    if (m_core.m_state != nullptr) {
        saved = jsonqt::parseJsonObject(QByteArray::fromStdString(m_core.m_state->setting("playback.state"))).value_or(Json::object());
    }
    const QString trackPath = jsonqt::qstr(saved, "trackPath");
    const std::string trackPathStd = trackPath.toStdString();
    const QString state = jsonqt::qstr(saved, "state");
    const int savedIdx = jsonqt::intField(saved, "queueIndex", -1);
    const Json *posVal = jsonqt::findField(saved, "positionMs");
    const qint64 positionMs = (posVal && posVal->is_string())
        ? jsonqt::qstrVal(*posVal).toLongLong()
        : jsonqt::int64Field(saved, "positionMs", 0);
    if (trackPath.isEmpty() || (state != QLatin1String("playing") && state != QLatin1String("paused"))) {
        return makeError(QStringLiteral("No saved playback state is available to resume"), QStringLiteral("unavailable"));
    }
    if (m_core.m_player == nullptr) {
        return makeError(QStringLiteral("Player is unavailable"), QStringLiteral("unavailable"));
    }

    int targetIdx = -1;
    const auto &q = m_core.m_player->queue();
    if (savedIdx >= 0 && static_cast<std::size_t>(savedIdx) < q.size()
        && q.at(static_cast<std::size_t>(savedIdx)).path == trackPathStd) {
        targetIdx = savedIdx;
    } else {
        for (std::size_t i = 0; i < q.size(); ++i) {
            if (q.at(i).path == trackPathStd) {
                targetIdx = static_cast<int>(i);
                break;
            }
        }
    }
    if (targetIdx < 0) {
        Track track = m_core.m_database != nullptr ? m_core.m_database->trackForPath(trackPathStd) : Track{};
        if (track.path.empty() && pathExistsQ(trackPath)) {
            track.path = trackPathStd;
            track.filename = fileNameQ(trackPath).toStdString();
            track.title = completeBaseNameQ(trackPath).toStdString();
        }
        if (track.path.empty()) {
            return makeError(QStringLiteral("Saved track is no longer available"), QStringLiteral("not-found"));
        }
        m_core.m_player->appendTracks({track});
        targetIdx = static_cast<int>(m_core.m_player->queue().size()) - 1;
    }

    const bool playing = state == QLatin1String("playing")
        && !m_core.m_player->queue().at(static_cast<std::size_t>(targetIdx)).hasServiceSource();
    if (m_core.m_playbackStateKeeper != nullptr) {
        m_core.m_playbackStateKeeper->resumeAt(targetIdx, std::max<qint64>(0, positionMs), playing, 0);
    } else {
        m_core.m_player->playAt(targetIdx, false, !playing);
        if (positionMs > 0) m_core.m_player->seekTo(positionMs);
    }
    publishDomainEvent(QStringLiteral("playback"), {QStringLiteral("resume")});
    return Json{
        {"action", "resume"},
        {"resumed", true},
        {"path", TrackJson::publicPath(trackPathStd)},
        {"position_sec", static_cast<double>(std::max<qint64>(0, positionMs)) / 1000.0},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleShufflePercent(const Json &args)
{
    if (!jsonqt::hasField(args, "library_percent") && !jsonqt::hasField(args, "radio_percent")) {
        return makeError(QStringLiteral("shuffle-percent needs \"library_percent\" and/or \"radio_percent\""),
                         QStringLiteral("invalid-request"));
    }
    if (jsonqt::hasField(args, "library_percent")) {
        const int pct = std::clamp(jsonqt::intField(args, "library_percent", 20), 0, 100);
        m_core.m_player->setLibraryShufflePercent(pct);
    }
    if (jsonqt::hasField(args, "radio_percent")) {
        const int pct = std::clamp(jsonqt::intField(args, "radio_percent", 80), 0, 100);
        m_core.m_player->setRadioShufflePercent(pct);
    }
    return Json{
        {"status", m_core.ipcStatus()},
        {"library_shuffle_percent", m_core.m_player->libraryShufflePercent()},
        {"radio_shuffle_percent", m_core.m_player->radioShufflePercent()},
    };
}

// ============================================================================
// 5. Playlists & Auto-saved Queue Snapshots
// ============================================================================


Json RuntimeIpcV2::handleQueueSnapshotsList()
{
    const Json root = m_core.m_queueSession ? m_core.m_queueSession->loadQueueSnapshotsRoot() : Json::object();
    Json savedArr = Json::array();
    Json backlogArr = Json::array();
    Json radioArr = Json::array();
    Json allArr = Json::array();
    QSet<QString> seenAutoIds;
    int ordinal = 1;

    const auto appendEntry = [&](const Json &snap, const QString &kind, Json &bucket, bool dedupeById) {
        if (!snap.is_object() || snap.empty()) return;
        const QString id = jsonqt::qstr(snap, "id");
        if (dedupeById && !id.isEmpty()) {
            if (seenAutoIds.contains(id)) return;
            seenAutoIds.insert(id);
        }
        const Json entry = normalizeSnapshotEntry(snap, kind, ordinal++);
        bucket.push_back(entry);
        allArr.push_back(entry);
    };

    for (const auto &v : jsonqt::fieldArray(root, "saved")) {
        if (v.is_object()) appendEntry(v, QStringLiteral("saved"), savedArr, /*dedupeById=*/false);
    }
    const Json previous = jsonqt::fieldObject(root, "previous");
    if (!previous.empty()) {
        const bool isRadio = jsonqt::qstr(previous, "source").trimmed() == QLatin1String("radio");
        appendEntry(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : jsonqt::fieldArray(root, "backlog")) {
        if (!v.is_object()) continue;
        const bool isRadio = jsonqt::qstr(v, "source").trimmed() == QLatin1String("radio");
        appendEntry(v, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"),
                    isRadio ? radioArr : backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : jsonqt::fieldArray(root, "regular")) {
        if (v.is_object()) appendEntry(v, QStringLiteral("regular"), backlogArr, /*dedupeById=*/true);
    }
    for (const auto &v : jsonqt::fieldArray(root, "radioBacklog")) {
        if (v.is_object()) appendEntry(v, QStringLiteral("radio_backlog"), radioArr, /*dedupeById=*/true);
    }
    for (const auto &v : jsonqt::fieldArray(root, "radio")) {
        if (v.is_object()) appendEntry(v, QStringLiteral("radio"), radioArr, /*dedupeById=*/true);
    }
    return Json{
        {"saved", std::move(savedArr)},
        {"backlog", std::move(backlogArr)},
        {"radio_backlog", std::move(radioArr)},
        {"snapshots", std::move(allArr)},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotTracks(const Json &args)
{
    if (m_core.m_queueSession == nullptr) {
        return makeError(QStringLiteral("Queue session is unavailable"));
    }
    const QString key = jsonqt::qstr(args, "key");
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-tracks requires \"key\""), QStringLiteral("invalid-request"));
    }
    const int offset = parseClampedInt(args, QStringLiteral("offset"), 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, QStringLiteral("limit"), kDefaultSnapshotLimit, 0, kMaxCollectionLimit);

    const Json root = m_core.m_queueSession->loadQueueSnapshotsRoot();
    Json found = Json::object();
    QString foundKind;
    int foundOrdinal = 1;
    int ordinal = 1;

    const auto matchesKey = [&key](const Json &snap) {
        if (!snap.is_object() || snap.empty()) return false;
        return jsonqt::qstr(snap, "key") == key
            || jsonqt::qstr(snap, "id") == key
            || compositeSnapshotKey(snap) == key;
    };
    const auto inspect = [&](const Json &snap, const QString &kind) -> bool {
        if (!snap.is_object() || snap.empty()) return false;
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
    for (const auto &v : jsonqt::fieldArray(root, "saved")) {
        if (v.is_object() && inspect(v, QStringLiteral("saved"))) { matched = true; break; }
    }
    if (!matched) {
        const Json previous = jsonqt::fieldObject(root, "previous");
        if (!previous.empty()) {
            const bool isRadio = jsonqt::qstr(previous, "source").trimmed() == QLatin1String("radio");
            matched = inspect(previous, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("previous"));
        }
    }
    if (!matched) {
        for (const auto &v : jsonqt::fieldArray(root, "backlog")) {
            if (!v.is_object()) continue;
            const bool isRadio = jsonqt::qstr(v, "source").trimmed() == QLatin1String("radio");
            if (inspect(v, isRadio ? QStringLiteral("radio_backlog") : QStringLiteral("backlog"))) {
                matched = true;
                break;
            }
        }
    }
    if (!matched) {
        for (const auto &v : jsonqt::fieldArray(root, "regular")) {
            if (v.is_object() && inspect(v, QStringLiteral("regular"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : jsonqt::fieldArray(root, "radioBacklog")) {
            if (v.is_object() && inspect(v, QStringLiteral("radio_backlog"))) { matched = true; break; }
        }
    }
    if (!matched) {
        for (const auto &v : jsonqt::fieldArray(root, "radio")) {
            if (v.is_object() && inspect(v, QStringLiteral("radio"))) { matched = true; break; }
        }
    }
    if (!matched) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }

    const Json normalized = normalizeSnapshotEntry(found, foundKind, foundOrdinal);
    const Json rawTracks = jsonqt::fieldArray(found, "tracks");
    const int total = static_cast<int>(rawTracks.size());
    const auto [start, end] = computeCollectionSlice(total, offset, limit);

    QVector<Track> tracks;
    tracks.reserve(static_cast<qsizetype>(end - start));
    bool hasExtensionTracks = false;
    for (int i = start; i < end; ++i) {
        const Json &rawItem = rawTracks[static_cast<std::size_t>(i)];
        const Json obj = rawItem.is_object() ? rawItem : Json::object();
        Track track = QueueSession::snapshotTrackFromJson(obj);
        if (track.durationMs <= 0) {
            if (const Json *durVal = jsonqt::findField(obj, "durationMs"); durVal && durVal->is_number()) {
                track.durationMs = jsonqt::int64Val(*durVal, 0);
            }
        }
        if (track.hasServiceSource() || isExtensionMedia(track.path)) {
            hasExtensionTracks = true;
        }
        tracks.push_back(std::move(track));
    }
    if (hasExtensionTracks) {
        m_core.hydrateExtensionTracks(tracks);
    }

    const int current = jsonqt::intField(normalized, "current_index", -1);
    const int playNextEnd = std::clamp(jsonqt::intField(found, "playNextInsertIndex", -1), -1, total);
    Json tracksOut = Json::array();
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        const auto &track = tracks.at(i);
        auto json = serializeTrack(track, start + i);
        addQueueTrackIndicators(json, track, start + i, current, playNextEnd);
        tracksOut.push_back(std::move(json));
    }
    return Json{
        {"key", jsonqt::jstr(jsonqt::qstr(normalized, "key"))},
        {"name", jsonqt::jstr(jsonqt::qstr(normalized, "name"))},
        {"kind", jsonqt::jstr(jsonqt::qstr(normalized, "kind"))},
        {"saved_at", jsonqt::fieldValue(normalized, "saved_at")},
        {"current_index", current},
        {"play_next_insert_index", playNextEnd},
        {"total_count", total},
        {"offset", start},
        {"limit", limit},
        {"has_more", end < total},
        {"tracks", std::move(tracksOut)},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotRestore(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString key = jsonqt::qstr(args, "key");
    if (key.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-restore requires \"key\""), QStringLiteral("invalid-request"));
    }
    const Json snap = m_core.m_queueSession->queueSnapshotByKey(key);
    if (!snap.is_object() || snap.empty()) {
        return makeError(QStringLiteral("Queue snapshot not found"), QStringLiteral("not-found"));
    }
    const int playIndex = jsonqt::intField(args, "play_index", 0);
    m_core.m_queueSession->restoreSnapshot(snap, key, playIndex);
    return Json{
        {"restored", true},
        {"key", jsonqt::jstr(key)},
        {"status", m_core.ipcStatus()},
        {"revision", static_cast<std::int64_t>(m_core.m_player->queueRevision())},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotSaveAs(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    const QString name = jsonqt::qstr(args, "name").trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshot-save-as requires a non-empty \"name\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_player == nullptr || m_core.m_player->queue().empty()) {
        return makeError(QStringLiteral("Queue is empty"), QStringLiteral("empty-queue"));
    }
    m_core.m_queueSession->saveCurrentQueueAs(name);
    return Json{
        {"saved", true},
        {"name", jsonqt::jstr(name)},
    };
}

Json RuntimeIpcV2::handleQueueSnapshotsRemove(const Json &args)
{
    if (m_core.m_queueSession == nullptr) return makeError(QStringLiteral("Queue session is unavailable"));
    QStringList keys;
    for (const auto &v : jsonqt::fieldArray(args, "keys")) {
        if (v.is_string()) {
            const QString s = jsonqt::qstrVal(v);
            if (!s.isEmpty()) keys.append(s);
        }
    }
    if (keys.isEmpty()) {
        return makeError(QStringLiteral("queue-snapshots-remove requires a non-empty \"keys\" array"),
                         QStringLiteral("invalid-request"));
    }
    const int removed = m_core.m_queueSession->removeSnapshots(keys);
    return Json{{"removed", removed}};
}

// ============================================================================
// 6. Files
// ============================================================================


Json RuntimeIpcV2::handleRateAlbum(const Json &args)
{
    const QString albumArtist = jsonqt::qstr(args, "album_artist");
    const QString albumTitle = jsonqt::qstr(args, "album_title");
    const QString releaseId = jsonqt::qstr(args, "release");
    const bool clear = jsonqt::boolField(args, "clear", false);
    int rating = -1;
    if (!clear) {
        rating = jsonqt::hasField(args, "rating")
            ? jsonqt::intField(args, "rating", -1)
            : jsonqt::intField(args, "rating0To100", -1);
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
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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
                    reply(Json{
                        {"release", jsonqt::jstr(subject)},
                        {"album_artist", jsonqt::jstr(albumArtist)},
                        {"album_title", jsonqt::jstr(albumTitle)},
                        {"rating", clear ? Rating::unset : rating},
                        {"cleared", clear},
                        {"edit_id", jsonqt::jstr(editId)},
                    });
                });
        };
        if (!releaseId.isEmpty()) {
            submitRelease(releaseId);
            return Json::object();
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
                    const std::string albumTitleStd = albumTitle.toStdString();
                    for (const Album &a : res.value->albums) {
                        if (a.title == albumTitleStd && a.browseId.starts_with("release_")) {
                            matchedRelease = QString::fromStdString(a.browseId);
                            break;
                        }
                    }
                }
                submitRelease(matchedRelease);
            });
        return Json::object();
    }

    if (albumArtist.isEmpty() || albumTitle.isEmpty()) {
        return makeError(QStringLiteral("rate-album requires \"album_artist\" and \"album_title\""),
                         QStringLiteral("invalid-request"));
    }
    if (m_core.m_database == nullptr) return makeError(QStringLiteral("Library database is unavailable"));
    const bool ok = clear
        ? m_core.m_database->clearUserAlbumRating(albumArtist.toStdString(), albumTitle.toStdString())
        : m_core.m_database->setUserAlbumRating(albumArtist.toStdString(), albumTitle.toStdString(), rating);
    if (!ok) {
        return makeError(QStringLiteral("rate-album failed: %1").arg(QString::fromStdString(m_core.m_database->lastError())));
    }
    ++m_libraryRevision;
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("album_rating")});
    return Json{
        {"album_artist", jsonqt::jstr(albumArtist)},
        {"album_title", jsonqt::jstr(albumTitle)},
        {"rating", clear ? Rating::unset : rating},
        {"cleared", clear},
    };
}

Json RuntimeIpcV2::handleTrackFlagsGet(const Json &args)
{
    const Json pathsArr = jsonqt::fieldArray(args, "paths");
    if (pathsArr.empty()) {
        return Json{{"flags", Json::object()}};
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    const auto sources = m_core.radioSources();
    QVector<Track> tracks;
    QStringList requestedPaths;
    tracks.reserve(static_cast<qsizetype>(pathsArr.size()));
    requestedPaths.reserve(static_cast<qsizetype>(pathsArr.size()));
    for (const auto &v : pathsArr) {
        const QString p = jsonqt::qstrVal(v);
        if (p.isEmpty()) continue;
        requestedPaths.push_back(p);
        Track t = m_core.ipcPathTrack(sources, p);
        if (t.path.empty()) t.path = p.toStdString();
        tracks.push_back(std::move(t));
    }

    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->trackFlags(
        ctx->token(), 1, std::move(tracks),
        [ctx, requestedPaths = std::move(requestedPaths), reply = std::move(reply)](
            Async::Result<LibraryReader::TrackFlagBatch> res) mutable {
            if (!res.ok() || !res.value) {
                reply(makeError(res.error.message.empty() ? QStringLiteral("Track flags lookup failed")
                                                          : QString::fromStdString(res.error.message)));
                return;
            }
            Json flagsObj = Json::object();
            for (const QString &p : requestedPaths) {
                const auto f = res.value->value(p);
                flagsObj[jsonqt::jstr(p)] = Json{
                    {"never_radio", f.neverRadio},
                    {"no_learn", f.noLearn},
                };
            }
            reply(Json{{"flags", std::move(flagsObj)}});
        });
    return Json::object();
}

Json RuntimeIpcV2::handleTrackFlagsSet(const Json &args)
{
    const QString flag = jsonqt::qstr(args, "flag").trimmed();
    if (flag != QLatin1String("never_radio") && flag != QLatin1String("no_learn")) {
        return makeError(QStringLiteral("track-flags-set \"flag\" must be never_radio or no_learn"),
                         QStringLiteral("invalid-request"));
    }
    const Json *onVal = jsonqt::findField(args, "on");
    if (!onVal || !onVal->is_boolean()) {
        return makeError(QStringLiteral("track-flags-set needs boolean \"on\""), QStringLiteral("invalid-request"));
    }
    const bool on = onVal->get<bool>();
    const Json pathsArr = jsonqt::fieldArray(args, "paths");
    if (pathsArr.empty()) {
        return makeError(QStringLiteral("track-flags-set requires a non-empty \"paths\" array"),
                         QStringLiteral("invalid-request"));
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }

    QVector<AppCore::TrackFlagEdit> edits;
    edits.reserve(static_cast<qsizetype>(pathsArr.size()));
    for (const auto &v : pathsArr) {
        const QString p = jsonqt::qstrVal(v);
        if (p.isEmpty()) continue;
        AppCore::TrackFlagEdit edit;
        edit.path = p;
        edit.on = on;
        edits.push_back(std::move(edit));
    }

    m_core.setTrackFlagsForSongsAsync(
        flag, edits,
        [this, flag, on, reply = std::move(reply)](QVector<AppCore::TrackFlagEditResult> results) mutable {
            Json arr = Json::array();
            for (const auto &r : results) {
                arr.push_back(Json{
                    {"path", jsonqt::jstr(r.path)},
                    {"ok", r.ok},
                    {"changed_paths", jsonqt::toJsonStringArray(r.changedPaths)},
                });
            }
            ++m_libraryRevision;
            publishDomainEvent(QStringLiteral("library"), {QStringLiteral("track_flags")});
            reply(Json{
                {"flag", jsonqt::jstr(flag)},
                {"on", on},
                {"results", std::move(arr)},
            });
        });
    return Json::object();
}

// ============================================================================
// 9. Extensions Catalogue
// ============================================================================


Json RuntimeIpcV2::radioStatusJson() const
{
    Json profilesArr = Json::array();
    const std::string activeProfile = m_core.activeRadioProfile().name;
    for (const RadioProfile &p : m_core.radioProfiles()) {
        profilesArr.push_back(Json{
            {"name", p.name},
            {"active", p.name == activeProfile},
            {"created_at", p.createdAtUtc},
            {"modified_at", p.modifiedAtUtc},
        });
    }

    Json tasteSeedsArr = Json::array();
    std::map<std::string, TasteProfile> seeds;
    std::string seedErr;
    if (TasteProfiles::load(&seeds, &seedErr)) {
        for (const auto &[k, v] : seeds) {
            tasteSeedsArr.push_back(k);
        }
    }

    Json seedPaths = Json::array();
    for (const QString &p : m_core.m_radioSessionSeedPaths) {
        seedPaths.push_back(TrackJson::publicPath(p.toStdString()));
    }

    return Json{
        {"active", m_core.m_player != nullptr && m_core.m_player->radioActive()},
        {"loading", m_core.radioLoading()},
        {"kind", jsonqt::jstr(m_core.m_radioSessionKind)},
        {"seed", Json{
            {"path", TrackJson::publicPath(m_core.m_radioSessionSeedPath.toStdString())},
            {"paths", std::move(seedPaths)},
            {"artist", jsonqt::jstr(m_core.m_radioSessionArtistName)},
            {"taste_seed", jsonqt::jstr(m_core.activeTasteSeedName())},
        }},
        {"exploration", m_core.radioExploration()},
        {"batch_size", m_core.radioBatchSize()},
        {"refill_threshold", m_core.radioRefillThreshold()},
        {"anchor_mode", jsonqt::jstr(m_core.radioAnchorMode())},
        {"adventurous", m_core.radioAdventurous()},
        {"active_profile", activeProfile},
        {"profiles", std::move(profilesArr)},
        {"taste_seeds", std::move(tasteSeedsArr)},
    };
}

Json RuntimeIpcV2::handleRadioStatus()
{
    return radioStatusJson();
}

Json RuntimeIpcV2::handleRadioToggle(const Json &args)
{
    if (m_core.m_player != nullptr && m_core.m_player->radioActive()) {
        m_core.stopRadio();
        Json out = radioStatusJson();
        out["action"] = "stopped";
        return out;
    }

    const QString artist = jsonqt::qstr(args, "artist").trimmed();
    if (!artist.isEmpty()) {
        const bool accepted = m_core.startArtistRadio(artist);
        if (!accepted) {
            return makeError(QStringLiteral("Artist radio could not be started"), QStringLiteral("unknown-artist"));
        }
        Json out = radioStatusJson();
        out["action"] = "started";
        return out;
    }

    QStringList seedPaths;
    if (const Json *seedsVal = jsonqt::findField(args, "seed_paths"); seedsVal && seedsVal->is_array()) {
        for (const auto &v : *seedsVal) {
            const QString p = jsonqt::qstrVal(v);
            if (!p.isEmpty()) seedPaths.append(p);
        }
    }
    if (seedPaths.isEmpty() && m_core.m_player != nullptr) {
        const QString cur = QString::fromStdString(m_core.m_player->currentTrack().path);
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
    Json out = radioStatusJson();
    out["action"] = "started";
    return out;
}

Json RuntimeIpcV2::handleExtensionRadioStart(const Json &args, const QString &actor)
{
    const auto *track = navigationTrack(args);
    const auto session = track && m_core.m_extensions
        ? m_core.m_extensions->readyTrackSession(*track, QStringLiteral("radio")) : std::nullopt;
    if (!session)
        return makeError(QStringLiteral("Extension radio is unavailable for this track"), QStringLiteral("unavailable"));
    if (jsonqt::fieldObject(args, "target") != trackSessionJson(*session))
        return makeError(QStringLiteral("Extension radio target is stale"), QStringLiteral("stale_connection"));

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    const auto media = MediaRef::fromUri(track->path);
    const auto occurrence = track->queueOccurrenceId;
    const auto revision = m_core.m_player->queueRevision();
    ExtensionRadioSeed seed;
    seed.kind = QStringLiteral("item");
    seed.id = QString::fromStdString(media->item);
    m_core.m_extensions->startExtensionRadio(session->extension, seed, {},
        [this, session, occurrence, revision, actor, reply = std::move(reply)](auto result) {
            if (!result.ok() || !result.value)
                return reply(makeError(result.error.message.empty() ? QStringLiteral("Extension radio could not start")
                                                                    : QString::fromStdString(result.error.message),
                                       QString::fromStdString(result.error.code)));
            if (result.value->tracks.isEmpty())
                return reply(makeError(QStringLiteral("Extension radio returned no tracks"), QStringLiteral("empty-radio")));
            const auto *current = navigationTrack(Json{{"occurrence_id", jsonqt::jstr(occurrence)}});
            if (!current || m_core.m_player->queueRevision() != revision
                || m_core.m_extensions->readyTrackSession(*current, QStringLiteral("radio")) != session)
                return reply(makeError(QStringLiteral("Extension radio target changed"), QStringLiteral("stale_navigation")));
            auto receipt = m_core.startServiceRadioQueue(*session, *current, *result.value, actor);
            if (jsonqt::hasField(receipt, "error")) return reply(std::move(receipt));
            receipt["started"] = true;
            receipt["title"] = jsonqt::jstr(result.value->title);
            reply(std::move(receipt));
        }, session->connection.id);
    return Json::object();
}

Json RuntimeIpcV2::handleRadioRefresh(const Json &args)
{
    if (m_core.m_player == nullptr) return makeError(QStringLiteral("Player is unavailable"));
    int targetRow = m_core.m_player->queueIndex();
    if (jsonqt::hasField(args, "occurrence_id")) {
        const QString occ = jsonqt::qstr(args, "occurrence_id");
        targetRow = m_core.m_player->indexOfOccurrence(occ.toStdString());
        if (targetRow < 0) {
            return makeError(QStringLiteral("Target queue occurrence was not found"), QStringLiteral("not-found"));
        }
    } else if (jsonqt::hasField(args, "row")) {
        targetRow = jsonqt::intField(args, "row", -1);
    }
    if (targetRow < 0 || static_cast<std::size_t>(targetRow) >= m_core.m_player->queue().size()) {
        return makeError(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
    }
    const bool refreshed = m_core.refreshRadioPicksBelow(targetRow);
    return Json{
        {"refreshed", refreshed},
        {"row", targetRow},
        {"status", m_core.ipcStatus()},
    };
}

Json RuntimeIpcV2::handleRadioConfigSet(const Json &args)
{
    const bool persist = jsonqt::boolField(args, "persist", true);
    if (jsonqt::hasField(args, "exploration")) {
        m_core.setRadioExploration(jsonqt::intField(args, "exploration", m_core.radioExploration()), persist);
    }
    if (jsonqt::hasField(args, "batch_size")) {
        m_core.setRadioBatchSize(jsonqt::intField(args, "batch_size", m_core.radioBatchSize()));
    }
    if (jsonqt::hasField(args, "refill_threshold")) {
        m_core.setRadioRefillThreshold(jsonqt::intField(args, "refill_threshold", m_core.radioRefillThreshold()));
    }
    if (jsonqt::hasField(args, "anchor_mode")) {
        m_core.setRadioAnchorMode(jsonqt::qstr(args, "anchor_mode"));
    }
    if (jsonqt::hasField(args, "adventurous")) {
        m_core.setRadioAdventurous(jsonqt::boolField(args, "adventurous"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("config")});
    return radioStatusJson();
}


Json RuntimeIpcV2::handleRatingTagsSync(const Json &args)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service) return makeError(QStringLiteral("Rating tag sync is unavailable"));
    const auto scope = jsonqt::qstr(args, "scope");
    if (scope != QLatin1String("track") && scope != QLatin1String("artist") && scope != QLatin1String("all")) {
        return makeError(QStringLiteral("Choose track, artist, or all"), QStringLiteral("invalid-request"));
    }
    if (service->isolated()) {
        return Json{{"review_required", true}};
    }
    if (scope == QLatin1String("track")) {
        if (!m_core.m_player || m_core.m_player->currentTrack().path.empty()) {
            return makeError(QStringLiteral("There is no current track"), QStringLiteral("not-found"));
        }
        service->syncCurrentTrack();
    } else if (scope == QLatin1String("artist")) {
        const auto artist = jsonqt::qstr(args, "artist").trimmed();
        if (artist.isEmpty()) return makeError(QStringLiteral("Choose an artist"), QStringLiteral("invalid-request"));
        service->syncArtist(artist);
    } else {
        service->syncAll();
    }
    return Json{{"requested", true}, {"running", service->running()}};
}

Json RuntimeIpcV2::handleRatingReview(const Json &args, bool resolve)
{
    auto *service = m_core.m_ratingSyncService;
    if (!service || !service->isolated()) return makeError(QStringLiteral("Core rating review is unavailable"));
    const auto action = jsonqt::qstr(args, "action");
    const auto token = jsonqt::qstr(args, "token");
    const auto recording = jsonqt::qstr(args, "recording");
    const auto path = jsonqt::qstr(args, "path");
    const auto split = jsonqt::qstr(args, "split");
    const auto before = jsonqt::int64Field(args, "before", 0);
    const bool splitAction = resolve && action == QLatin1String("split_recording");
    if (resolve && !splitAction && (token.isEmpty() || (action != QLatin1String("apply") && action != QLatin1String("keep_file")))) {
        return makeError(QStringLiteral("Choose a current review item and action"), QStringLiteral("invalid-request"));
    }
    if (splitAction && jsonqt::qstr(args, "link").isEmpty()) {
        return makeError(QStringLiteral("Choose a recording match to split"), QStringLiteral("invalid-request"));
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (splitAction) {
        service->splitRecording(jsonqt::jstr(jsonqt::qstr(args, "link")),
            [send](std::string id, QString error) {
                if (*send) (*send)(error.isEmpty() ? Json{{"split", id}}
                                                 : makeError(error, QStringLiteral("rating-review-error")));
            });
        return Json::object();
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
                if (*send) (*send)(failure.isEmpty() ? Json{{"resolved", true}}
                                                    : makeError(failure, QStringLiteral("rating-review-error")));
            });
            return;
        }
        Json items = Json::array();
        Json choices = Json::array();
        for (const auto &row : rows) items.push_back(ratingReviewRowJson(row));
        for (const auto &choice : splits) {
            choices.push_back(Json{
                {"link", choice.link},
                {"left", choice.left},
                {"right", choice.right},
                {"split", choice.split},
            });
        }
        Json out = {
            {"items", std::move(items)},
            {"splits", std::move(choices)},
            {"recording", subject},
        };
        if (path.isEmpty() && recording.isEmpty() && !rows.empty()) {
            out["before"] = static_cast<std::int64_t>(rows.back().target.id);
        }
        (*send)(std::move(out));
    };
    if (!recording.isEmpty() || !path.isEmpty()) {
        Track track;
        track.path = path.toStdString();
        service->reviewRecording(std::move(track), recording.toStdString(),
            split.isEmpty() ? std::nullopt : std::optional(split.toStdString()), finish);
    } else {
        service->review(before > 0 ? std::optional<std::int64_t>(before) : std::nullopt,
            [finish](auto rows, auto error) { finish({}, std::move(rows), {}, std::move(error)); });
    }
    return Json::object();
}

Json RuntimeIpcV2::handlePersonalAnnotation(const Json &args, bool resolve, bool clearRating)
{
    using namespace muzaiten::domain;
    auto recording = jsonqt::qstr(args, "recording");
    auto path = jsonqt::qstr(args, "path");
    const auto connection = jsonqt::qstr(args, "extension_connection_id");
    if (!resolve && recording.isEmpty() && isExtensionMedia(path.toStdString())) {
        const auto track = findCachedExtensionTrack(path, connection);
        if (track && track->localCatalogue) recording = QString::fromStdString(track->localCatalogue->recording);
        if (recording.isEmpty() && m_core.m_player) {
            const std::string pathStd = path.toStdString();
            const std::string connStd = connection.toStdString();
            for (const auto &row : m_core.m_player->queue()) {
                if (row.path == pathStd && row.extensionConnectionId == connStd && row.localCatalogue) {
                    recording = QString::fromStdString(row.localCatalogue->recording);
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

    const auto kind = jsonqt::qstr(args, "kind");
    const Json *value = jsonqt::findField(args, "value");
    const bool preference = kind == QLatin1String("preference");
    const Json *heads = jsonqt::findField(args, "expected_heads");
    const bool valueValid = value && (preference
        ? (value->is_null() || (value->is_string()
            && (jsonqt::qstrVal(*value) == QLatin1String("like") || jsonqt::qstrVal(*value) == QLatin1String("dislike"))))
        : (value->is_null() || (jsonqt::intVal(*value, -1) >= 0 && jsonqt::intVal(*value, -1) <= 100)));
    if (resolve && ((!preference && kind != QLatin1String("rating")) || !heads || !heads->is_array()
        || heads->empty() || heads->size() > 1024 || !valueValid)) {
        return makeError(QStringLiteral("Choose a valid resolution and the inspected revision heads"), QStringLiteral("invalid-request"));
    }
    std::vector<std::string> expected;
    if (heads && heads->is_array()) {
        for (const auto &head : *heads) {
            if (!head.is_string() || head.get_ref<const std::string &>().empty()) {
                return makeError(QStringLiteral("Invalid annotation revision head"), QStringLiteral("invalid-request"));
            }
            expected.push_back(head.get<std::string>());
        }
    }
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (resolve) {
        const QString resolvedPref = preference ? (value ? jsonqt::qstrVal(*value, QStringLiteral("clear")) : QStringLiteral("clear")) : QString{};
        m_core.m_ratingSyncService->editPersonalAnnotation(recording,
            resolvedPref, value ? jsonqt::intVal(*value, -1) : -1, std::move(expected),
            [this, send, recording, preference, resolvedPref](QString id, QString error) {
                if (!*send) return;
                if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                if (preference && m_core.m_player != nullptr) {
                    m_core.m_player->updateTrackPreference({}, resolvedPref.toStdString(), recording.toStdString());
                }
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                (*send)(Json{{"recording", jsonqt::jstr(recording)}, {"edit", jsonqt::jstr(id)}});
            });
        return Json::object();
    }
    auto out = std::make_shared<Json>(Json::object());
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
                Json revisionHeads = Json::array();
                Json values = Json::array();
                for (const auto &head : view.heads) {
                    revisionHeads.push_back(head.id);
                    Json annotationValue = nullptr;
                    if (head.value) {
                        if (const auto *number = std::get_if<std::uint64_t>(&head.value->data)) annotationValue = static_cast<std::int64_t>(*number);
                        else if (const auto *text = std::get_if<std::string>(&head.value->data)) annotationValue = *text;
                    }
                    const char *state = head.state == PersonalState::Set ? "set"
                        : head.state == PersonalState::Cleared ? "cleared"
                        : head.state == PersonalState::Erased ? "erased"
                        : head.state == PersonalState::Withheld ? "withheld"
                        : "unknown";
                    values.push_back(Json{
                        {"id", head.id},
                        {"state", state},
                        {"origin", head.origin},
                        {"value", std::move(annotationValue)},
                    });
                }
                return Json{
                    {"heads", std::move(revisionHeads)},
                    {"values", std::move(values)},
                    {"conflict", view.conflict()},
                };
            };
            *out = Json{
                {"recording", subject},
                {"rating", expose(views->front().ratings)},
                {"preference", expose(views->front().preference.group)},
            };
            return {};
        }, [this, send, out, clearRating, ratingHeads](CoreResult<PairedCut> result) {
            if (!*send) return;
            if (!result) return (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("annotation-error")));
            if (!clearRating) return (*send)(*out);
            const auto subject = jsonqt::qstr(*out, "recording");
            m_core.m_ratingSyncService->editPersonalAnnotation(subject, {}, -1, std::move(*ratingHeads),
                [this, send, subject](QString id, QString error) {
                    if (!*send) return;
                    if (!error.isEmpty()) return (*send)(makeError(error, QStringLiteral("annotation-error")));
                    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("annotations")});
                    (*send)(Json{{"recording", jsonqt::jstr(subject)}, {"edit", jsonqt::jstr(id)}});
                });
        });
    if (!read && *send) (*send)(makeError(QString::fromStdString(read.error().detail), QStringLiteral("annotation-error")));
    return Json::object();
}

Json RuntimeIpcV2::handleDuplicateCopies(const Json &args, bool edit)
{
    using namespace muzaiten::domain;
    const auto group = jsonqt::int64Field(args, "group_id", -1);
    const Json *pathVal = jsonqt::findField(args, "path");
    if (edit && (group < 0 || (pathVal && !pathVal->is_string()))) {
        return makeError(QStringLiteral("Choose a duplicate group and copy"), QStringLiteral("invalid-request"));
    }
    const QString pathStr = pathVal ? jsonqt::qstrVal(*pathVal) : QString{};
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    auto send = std::make_shared<IpcServer::Reply>(std::move(reply));
    if (edit && m_core.m_selectedHistory) {
        m_core.editContentGroupPin(group, pathStr, m_alive.token(), [this, send](CoreResult<void> result) {
            if (!*send) return;
            if (result) {
                publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
                (*send)(Json{{"updated", true}});
            } else {
                (*send)(makeError(QString::fromStdString(result.error().detail), QStringLiteral("duplicate-pin-error")));
            }
        });
        return Json::object();
    }
    if (edit) {
        if (!m_core.m_database) {
            (*send)(makeError(QStringLiteral("The library is unavailable")));
            return Json::object();
        }
        FeatureStore features(m_core.featuresPath().toStdString());
        const std::string pathStd = pathStr.toStdString();
        const auto groupPaths = features.pathsInGroup(group);
        if (!features.isOpen() || groupPaths.size() < 2
            || (!pathStd.empty() && !std::ranges::contains(groupPaths, pathStd))) {
            (*send)(makeError(QStringLiteral("The selected duplicate group or copy is unavailable"), QStringLiteral("not-found")));
            return Json::object();
        }
        const bool ok = pathStd.empty() ? m_core.m_database->removeContentGroupPin(group)
            : m_core.m_database->setContentGroupPin(group, pathStd);
        if (ok) publishDomainEvent(QStringLiteral("library"), {QStringLiteral("duplicate_copies")});
        (*send)(ok ? Json{{"updated", true}} : makeError(QString::fromStdString(m_core.m_database->lastError())));
        return Json::object();
    }
    auto ctx = std::make_shared<muzaiten::native::AliveGuard>();
    ensureLibraryReader()->read(ctx->token(), 1, [](LibraryReader::Stores &stores) {
        if (!stores.selectedCatalogue) return AudioAnalysisData::loadDuplicateGroups(stores.library, stores.features);
        const auto core = CoreStore::open(*stores.selectedCatalogue);
        if (!core) throw std::runtime_error(core.error().detail);
        auto groups = AudioAnalysisData::loadDuplicateGroups(*core, stores.library, stores.features);
        if (!groups) throw std::runtime_error(groups.error().detail);
        return std::move(*groups);
    }, [ctx, send](Async::Result<std::vector<AudioAnalysisData::DuplicateGroup>> result) {
        if (!*send) return;
        if (!result.ok() || !result.value) {
            return (*send)(makeError(QString::fromStdString(result.error.message), QStringLiteral("duplicate-list-error")));
        }
        Json list = Json::array();
        for (const auto &duplicate : *result.value) {
            Json copies = Json::array();
            for (const auto &copy : duplicate.copies) {
                copies.push_back(Json{
                    {"path", copy.path},
                    {"title", copy.title},
                    {"artist", copy.artist},
                    {"album", copy.album},
                    {"codec", copy.codec},
                    {"bit_depth", copy.bitDepth},
                    {"sample_rate_hz", copy.sampleRateHz},
                    {"bitrate_kbps", copy.bitrateKbps},
                    {"size_bytes", static_cast<std::int64_t>(pathFileSizeQ(QString::fromStdString(copy.path)))},
                    {"quality", copy.qualitySummary},
                    {"pinned", copy.pinned},
                    {"best", copy.best},
                });
            }
            list.push_back(Json{{"id", static_cast<std::int64_t>(duplicate.groupId)}, {"copies", std::move(copies)}});
        }
        (*send)(Json{{"groups", std::move(list)}});
    });
    return Json::object();
}

Json RuntimeIpcV2::handleRadioProfileEdit(const Json &args)
{
    const QString action = jsonqt::qstr(args, "action");
    const QString name = jsonqt::qstr(args, "name").trimmed();
    const QString expected = jsonqt::qstr(args, "expected_profile");
    const RadioProfile before = m_core.activeRadioProfile();
    if (!expected.isEmpty() && expected.toStdString() != before.name) {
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
        const Json *weights = jsonqt::findField(args, "weights");
        const Json *decay = jsonqt::findField(args, "session_decay");
        if ((weights && !weights->is_object()) || (decay && !decay->is_object())) {
            return makeError(QStringLiteral("Weights and session decay must be JSON objects"), QStringLiteral("invalid-request"));
        }
        if (weights) {
            for (auto it = weights->begin(); it != weights->end(); ++it) {
                const std::string &k = it.key();
                const auto specs = TrackScorer::weightSpecs();
                const auto spec = std::ranges::find(specs, k, &TrackScorer::WeightSpec::key);
                if (spec == specs.end() || !it.value().is_number()
                    || it.value().get<double>() < spec->minimum || it.value().get<double>() > spec->maximum) {
                    return makeError(QStringLiteral("Invalid radio weight: %1").arg(QString::fromStdString(k)),
                                     QStringLiteral("invalid-request"));
                }
                TrackScorer::setWeightValue(draft.weights, k, it.value().get<double>());
            }
        }
        if (decay) {
            for (auto it = decay->begin(); it != decay->end(); ++it) {
                const QString k = QString::fromStdString(it.key());
                const Json &value = it.value();
                if (k == QLatin1String("start_after") && jsonqt::intVal(value, -1) >= 1 && jsonqt::intVal(value, -1) <= 1000) {
                    draft.sessionDecay.decayStartTrack = jsonqt::intVal(value);
                } else if (k == QLatin1String("curve") && value.is_string()
                           && (jsonqt::qstrVal(value) == QLatin1String("linear")
                               || jsonqt::qstrVal(value) == QLatin1String("exponential"))) {
                    draft.sessionDecay.decayCurve = jsonqt::qstrVal(value) == QLatin1String("exponential") ? 1.0 : 0.0;
                } else if (value.is_number() && value.get<double>() >= 0 && value.get<double>() <= 1
                           && k == QLatin1String("novelty_floor")) {
                    draft.sessionDecay.noveltyDecayFloor = value.get<double>();
                } else if (value.is_number() && value.get<double>() >= 0 && value.get<double>() <= 1
                           && k == QLatin1String("rating_floor")) {
                    draft.sessionDecay.ratingDecayFloor = value.get<double>();
                } else {
                    return makeError(QStringLiteral("Invalid session decay setting: %1").arg(k), QStringLiteral("invalid-request"));
                }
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

Json RuntimeIpcV2::handleRadioProfileExchange(const Json &args)
{
    const auto path = jsonqt::qstr(args, "path").trimmed();
    const auto action = jsonqt::qstr(args, "action");
    if (path.isEmpty() || !path.startsWith(u'/')) {
        return makeError(QStringLiteral("Choose an absolute path for the radio profile"), QStringLiteral("invalid-request"));
    }
    std::string ioError;
    if (action == QLatin1String("export")) {
        if (!RadioProfileExchange::write(path.toStdString(), m_core.activeRadioProfile(),
                jsonqt::boolField(args, "allow_learned"),
                jsonqt::boolField(args, "replace"), &ioError)) {
            return makeError(QString::fromStdString(ioError), QStringLiteral("profile-export-failed"));
        }
        return Json{{"exported", true}};
    }
    if (action != QLatin1String("import")) {
        return makeError(QStringLiteral("Choose import or export"), QStringLiteral("invalid-request"));
    }
    RadioProfile profile;
    QString error;
    if (!RadioProfileExchange::read(path.toStdString(), &profile, &ioError)) {
        return makeError(QString::fromStdString(ioError), QStringLiteral("profile-import-failed"));
    }
    if (!m_core.importRadioProfile(profile, jsonqt::boolField(args, "replace"), &error)) {
        return makeError(error, QStringLiteral("profile-import-failed"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return handleRadioProfilesList();
}

Json RuntimeIpcV2::handleRadioProfilesList()
{
    const std::string activeName = m_core.activeRadioProfile().name;
    const int exploration = m_core.radioExploration();
    const int batchSize = m_core.radioBatchSize();
    const int refillThreshold = m_core.radioRefillThreshold();
    const QString anchorMode = m_core.radioAnchorMode();
    const auto specs = TrackScorer::weightSpecs();

    Json weightSpecs = Json::array();
    for (const auto &spec : specs) {
        weightSpecs.push_back(Json{
            {"key", jsonqt::jstr(spec.key)},
            {"label", jsonqt::jstr(spec.label)},
            {"minimum", spec.minimum},
            {"maximum", spec.maximum},
        });
    }
    Json profilesArr = Json::array();
    for (const RadioProfile &p : m_core.radioProfiles()) {
        Json weightsObj = Json::object();
        for (const TrackScorer::WeightSpec &spec : specs) {
            double val = spec.defaultValue;
            TrackScorer::weightValue(p.weights, spec.key, &val);
            weightsObj[jsonqt::jstr(spec.key)] = val;
        }
        profilesArr.push_back(Json{
            {"name", jsonqt::jstr(p.name)},
            {"active", p.name == activeName},
            {"exploration", exploration},
            {"batch_size", batchSize},
            {"refill_threshold", refillThreshold},
            {"anchor_mode", jsonqt::jstr(anchorMode)},
            {"created_at", jsonqt::jstr(p.createdAtUtc)},
            {"modified_at", jsonqt::jstr(p.modifiedAtUtc)},
            {"weights", std::move(weightsObj)},
            {"session_decay", Json{
                {"start_after", p.sessionDecay.decayStartTrack},
                {"curve", p.sessionDecay.decayCurve >= 0.5 ? "exponential" : "linear"},
                {"novelty_floor", p.sessionDecay.noveltyDecayFloor},
                {"rating_floor", p.sessionDecay.ratingDecayFloor},
            }},
        });
    }

    return Json{
        {"active_profile", jsonqt::jstr(activeName)},
        {"exploration", exploration},
        {"batch_size", batchSize},
        {"refill_threshold", refillThreshold},
        {"anchor_mode", jsonqt::jstr(anchorMode)},
        {"adventurous", m_core.radioAdventurous()},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"profiles", std::move(profilesArr)},
        {"weight_specs", std::move(weightSpecs)},
    };
}

Json RuntimeIpcV2::handleRadioProfileSelect(const Json &args)
{
    const QString name = jsonqt::qstr(args, "name").trimmed();
    if (name.isEmpty()) {
        return makeError(QStringLiteral("radio-profile-select requires \"name\""), QStringLiteral("invalid-request"));
    }
    if (!m_core.selectRadioProfile(name)) {
        return makeError(QStringLiteral("Radio profile not found"), QStringLiteral("not-found"));
    }
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile")});
    return Json{
        {"active_profile", jsonqt::jstr(m_core.activeRadioProfile().name)},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"status", radioStatusJson()},
    };
}

Json RuntimeIpcV2::handleRadioProfileUndo()
{
    const bool applied = m_core.undoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    Json out = rankingConfigJson();
    out["applied"] = applied;
    return out;
}

Json RuntimeIpcV2::handleRadioProfileRedo()
{
    const bool applied = m_core.redoRadioProfile();
    if (applied) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("profile"), QStringLiteral("weights")});
    }
    Json out = rankingConfigJson();
    out["applied"] = applied;
    return out;
}

Json RuntimeIpcV2::collectExclusionsJson() const
{
    Json out = Json::array();
    if (m_core.m_database == nullptr) return out;

    const auto neverRadioSet = m_core.m_database->flaggedPaths(Database::TrackFlag::NeverRadio);
    std::vector<std::string> neverRadio(neverRadioSet.begin(), neverRadioSet.end());
    std::sort(neverRadio.begin(), neverRadio.end());
    for (const std::string &path : neverRadio) {
        out.push_back(Json{
            {"kind", "track"},
            {"value", TrackJson::publicPath(path)},
        });
    }

    const auto ignoredGenresSet = m_core.m_database->ignoredRadioGenres();
    std::vector<std::string> ignoredGenres(ignoredGenresSet.begin(), ignoredGenresSet.end());
    std::sort(ignoredGenres.begin(), ignoredGenres.end());
    for (const std::string &genre : ignoredGenres) {
        out.push_back(Json{
            {"kind", "genre"},
            {"value", genre},
        });
    }

    const Search::RankConfig rankCfg = Search::RankConfig::fromJsonString(
        m_core.m_database->setting("search.ranking"));
    for (const Search::ExcludeRule &rule : rankCfg.excludes) {
        out.push_back(Json{
            {"kind", rule.scope == Search::ExcludeScope::Path ? "path" : "any"},
            {"value", rule.glob},
        });
    }

    const Json custom = jsonqt::parseJsonArray(
        QByteArray::fromStdString(m_core.m_database->setting("taste.exclusions"))).value_or(Json::array());
    for (const Json &v : custom) {
        const QString kind = jsonqt::qstr(v, "kind").trimmed().toLower();
        const QString value = jsonqt::qstr(v, "value").trimmed();
        if (!kind.isEmpty() && !value.isEmpty()) {
            out.push_back(Json{
                {"kind", jsonqt::jstr(kind)},
                {"value", jsonqt::jstr(value)},
            });
        }
    }
    return out;
}

Json RuntimeIpcV2::handleTasteProfileStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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

            std::unordered_map<std::string, Track> trackByPath;
            std::unordered_map<std::string, std::vector<std::string>> genresByPath;
            std::unordered_map<std::string, std::string> genreAliases;

            if (stores.selectedCatalogue != nullptr) {
                const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
                if (core) {
                    if (const auto gs = core->genreSettings()) {
                        genreAliases = gs->aliases;
                        for (const auto &ig : gs->ignored) {
                            snap.coreIgnoredGenres.push_back(QString::fromStdString(ig));
                        }
                    }
                    if (const auto files = SelectedRadioLibrary::read(*core, stores.library)) {
                        for (const auto &[filePath, file] : *files) {
                            trackByPath.insert_or_assign(file.track.path, file.track);
                            genresByPath.insert_or_assign(file.track.path, file.foldedGenres);
                        }
                    }
                }
            } else {
                genreAliases = stores.library.genreAliases();
                const std::vector<Track> all = stores.library.allTracks();
                trackByPath.reserve(all.size());
                for (const Track &t : all) {
                    trackByPath.insert_or_assign(t.path, t);
                    std::vector<std::string> genres = stores.library.genresForTrack(t.path);
                    if (!genres.empty()) {
                        genresByPath.insert_or_assign(t.path, std::move(genres));
                    }
                }
            }

            const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> affinities = stores.history.trackAffinities();
            const QList<ListenHistoryStore::HistoryRow> listens = stores.historyRows(kMaxCollectionLimit, 0);

            std::unordered_map<std::string, int> listenCountsByPath;
            std::unordered_map<std::string, Track> fallbackTrackByPath;
            for (const ListenHistoryStore::HistoryRow &row : listens) {
                const std::string key = !row.track.path.empty()
                    ? row.track.path
                    : (row.track.artistName + '\x1f' + row.track.title);
                ++listenCountsByPath[key];
                fallbackTrackByPath.try_emplace(key, row.track);
            }

            std::unordered_set<std::string> allKeys;
            for (const auto &[k, v] : affinities) allKeys.insert(k);
            for (const auto &[k, v] : listenCountsByPath) allKeys.insert(k);

            QHash<QString, ArtistAgg> artistMap;
            QHash<QString, GenreAgg> genreMap;

            for (const std::string &key : allKeys) {
                const auto affIt = affinities.find(key);
                const ListenHistoryStore::TrackAffinityRow aff = affIt != affinities.end()
                    ? affIt->second : ListenHistoryStore::TrackAffinityRow{};
                const auto lcIt = listenCountsByPath.find(key);
                const int listenCount = lcIt != listenCountsByPath.end() ? lcIt->second : 0;
                const int plays = std::max({aff.listenCount, aff.baselineMax, listenCount});
                if (plays <= 0 && aff.playEvents <= 0) continue;

                Track t;
                if (const auto tIt = trackByPath.find(key); tIt != trackByPath.end()) {
                    t = tIt->second;
                } else if (const auto fbIt = fallbackTrackByPath.find(key); fbIt != fallbackTrackByPath.end()) {
                    t = fbIt->second;
                }
                const QString title = !t.title.empty()
                    ? QString::fromStdString(t.title)
                    : (!t.filename.empty() ? QString::fromStdString(t.filename) : completeBaseNameQ(QString::fromStdString(key)));
                const QString artist = QString::fromStdString(!t.artistName.empty() ? t.artistName : t.albumArtistName);

                double score = static_cast<double>(plays)
                    + static_cast<double>(aff.finished) * 0.5
                    - static_cast<double>(aff.skipped) * 0.25;
                if (t.effectiveRating0To100 >= 0) {
                    score += (static_cast<double>(t.effectiveRating0To100) / 100.0) * 1.5;
                }
                if (score < 0.0) score = 0.0;

                snap.topTracks.push_back(TrackAgg{
                    title, artist, QString::fromStdString(t.albumTitle),
                    QString::fromStdString(TrackJson::publicPath(t.path.empty() ? key : t.path)), score, plays});

                if (!artist.isEmpty()) {
                    const QString foldedArtist = artist.toLower();
                    auto &agg = artistMap[foldedArtist];
                    if (agg.name.isEmpty()) agg.name = artist;
                    agg.score += score;
                    agg.plays += plays;
                }

                if (const auto gIt = genresByPath.find(key); gIt != genresByPath.end()) {
                    QSet<QString> seenCanon;
                    for (const std::string &g : gIt->second) {
                        const std::string canonStd = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canonStd.empty() || GenreTags::isNonGenre(canonStd)) continue;
                        const QString canon = QString::fromStdString(canonStd);
                        if (seenCanon.contains(canon)) continue;
                        seenCanon.insert(canon);
                        auto &gAgg = genreMap[canon];
                        if (gAgg.name.isEmpty()) gAgg.name = canon;
                        gAgg.score += score;
                        gAgg.plays += plays;
                    }
                }
            }

            // Fallback to library genre counts when no listening history exists yet.
            if (genreMap.isEmpty()) {
                for (const auto &[pathKey, genres] : genresByPath) {
                    QSet<QString> seenCanon;
                    for (const std::string &g : genres) {
                        const std::string canonStd = GenreTags::canonical(GenreTags::folded(g), genreAliases);
                        if (canonStd.empty() || GenreTags::isNonGenre(canonStd)) continue;
                        const QString canon = QString::fromStdString(canonStd);
                        if (seenCanon.contains(canon)) continue;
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
                (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Taste profile read failed")
                                                                   : QString::fromStdString(res.error.message)));
                return;
            }
            const TasteSnapshot &snap = *res.value;
            Json artistsArr = Json::array();
            for (const ArtistAgg &a : snap.topArtists) {
                artistsArr.push_back(Json{
                    {"name", jsonqt::jstr(a.name)},
                    {"score", std::round(a.score * 100.0) / 100.0},
                    {"plays", a.plays},
                });
            }
            Json genresArr = Json::array();
            for (const GenreAgg &g : snap.topGenres) {
                genresArr.push_back(Json{
                    {"name", jsonqt::jstr(g.name)},
                    {"score", std::round(g.score * 100.0) / 100.0},
                    {"plays", g.plays},
                });
            }
            Json tracksArr = Json::array();
            for (const TrackAgg &t : snap.topTracks) {
                tracksArr.push_back(Json{
                    {"title", jsonqt::jstr(t.title)},
                    {"artist", jsonqt::jstr(t.artist)},
                    {"album", jsonqt::jstr(t.album)},
                    {"path", jsonqt::jstr(t.path)},
                    {"score", std::round(t.score * 100.0) / 100.0},
                    {"plays", t.plays},
                });
            }

            Json exclusions = collectExclusionsJson();
            if (m_core.m_selectedHistory && !snap.coreIgnoredGenres.isEmpty()) {
                QSet<QString> existingGenres;
                for (const Json &v : exclusions) {
                    if (jsonqt::qstr(v, "kind") == QLatin1String("genre")) {
                        existingGenres.insert(jsonqt::qstr(v, "value"));
                    }
                }
                QStringList sortedCore = snap.coreIgnoredGenres;
                std::sort(sortedCore.begin(), sortedCore.end());
                for (const QString &g : sortedCore) {
                    if (!existingGenres.contains(g)) {
                        exclusions.push_back(Json{
                            {"kind", "genre"},
                            {"value", jsonqt::jstr(g)},
                        });
                    }
                }
            }

            Json tasteSeeds = Json::array();
            std::map<std::string, TasteProfile> seeds;
            std::string seedErr;
            if (TasteProfiles::load(&seeds, &seedErr)) {
                for (const auto &[k, v] : seeds) {
                    tasteSeeds.push_back(k);
                }
            }

            (*sharedReply)(Json{
                {"total_listens", snap.totalListens},
                {"top_artists", std::move(artistsArr)},
                {"top_genres", std::move(genresArr)},
                {"top_tracks", std::move(tracksArr)},
                {"exclusions", std::move(exclusions)},
                {"taste_seeds", std::move(tasteSeeds)},
                {"active_taste_seed", jsonqt::jstr(m_core.activeTasteSeedName())},
            });
        });
    return Json::object();
}

Json RuntimeIpcV2::handleTasteProfileExclude(const Json &args)
{
    const QString kind = jsonqt::qstr(args, "kind").trimmed().toLower();
    const QString value = jsonqt::qstr(args, "value").trimmed();
    const bool remove = jsonqt::boolField(args, "remove", false);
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
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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
                    (*sharedReply)(Json{
                        {"kind", jsonqt::jstr(kind)},
                        {"value", jsonqt::jstr(value)},
                        {"removed", remove},
                        {"exclusions", collectExclusionsJson()},
                    });
                });
            return Json::object();
        }
        if (!m_core.setTrackFlagForSong(value, QStringLiteral("never_radio"), !remove)) {
            return makeError(QStringLiteral("Track not found or could not update track exclusion"),
                             QStringLiteral("not-found"));
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return Json{
            {"kind", jsonqt::jstr(kind)},
            {"value", jsonqt::jstr(value)},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("genre")) {
        const std::string foldedStd = GenreTags::folded(value.toStdString());
        if (foldedStd.empty()) {
            return makeError(QStringLiteral("Genre name cannot be empty"), QStringLiteral("invalid-request"));
        }
        const QString folded = QString::fromStdString(foldedStd);
        const muzaiten::domain::EditIgnoredRadioGenre edit{foldedStd, !remove, !remove};
        if (m_core.m_selectedHistory) {
            auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
            if (!reply) {
                if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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
                    (*sharedReply)(Json{
                        {"kind", jsonqt::jstr(kind)},
                        {"value", jsonqt::jstr(*res)},
                        {"removed", remove},
                        {"exclusions", collectExclusionsJson()},
                    });
                });
            return Json::object();
        }
        std::string errStd;
        const std::string canonical = GenreCuration::editLegacySettings(*m_core.m_database, edit, errStd);
        if (!errStd.empty()) {
            return makeError(QString::fromStdString(errStd));
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
        return Json{
            {"kind", jsonqt::jstr(kind)},
            {"value", canonical},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("path") || kind == QLatin1String("any")) {
        Search::RankConfig cfg = Search::RankConfig::fromJsonString(
            m_core.m_database->setting("search.ranking"));
        const Search::ExcludeScope scope = kind == QLatin1String("path")
            ? Search::ExcludeScope::Path
            : Search::ExcludeScope::AnyField;
        const std::string valueStd = value.toStdString();
        if (remove) {
            std::erase_if(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == valueStd;
            });
        } else {
            const bool exists = std::ranges::any_of(cfg.excludes, [&](const Search::ExcludeRule &r) {
                return r.scope == scope && r.glob == valueStd;
            });
            if (!exists) {
                cfg.excludes.push_back(Search::ExcludeRule{valueStd, scope});
            }
        }
        if (!m_core.m_database->setSetting("search.ranking", cfg.toJsonString())) {
            return makeError(QString::fromStdString(m_core.m_database->lastError()));
        }
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return Json{
            {"kind", jsonqt::jstr(kind)},
            {"value", jsonqt::jstr(value)},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    if (kind == QLatin1String("artist") || kind == QLatin1String("pattern") || kind == QLatin1String("album")) {
        Json current = jsonqt::parseJsonArray(
            QByteArray::fromStdString(m_core.m_database->setting("taste.exclusions"))).value_or(Json::array());
        Json next = Json::array();
        bool exists = false;
        for (const Json &v : current) {
            const QString k = jsonqt::qstr(v, "kind").trimmed().toLower();
            const QString val = jsonqt::qstr(v, "value").trimmed();
            if (k.isEmpty() || val.isEmpty()) continue;
            if (k == kind && val.compare(value, Qt::CaseInsensitive) == 0) {
                exists = true;
                if (remove) continue;
            }
            next.push_back(Json{{"kind", jsonqt::jstr(k)}, {"value", jsonqt::jstr(val)}});
        }
        if (!remove && !exists) {
            next.push_back(Json{{"kind", jsonqt::jstr(kind)}, {"value", jsonqt::jstr(value)}});
        }
        if (!m_core.m_database->setSetting(
                "taste.exclusions",
                jsonqt::toJsonQString(next).toStdString())) {
            return makeError(QString::fromStdString(m_core.m_database->lastError()));
        }
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("exclusions")});
        return Json{
            {"kind", jsonqt::jstr(kind)},
            {"value", jsonqt::jstr(value)},
            {"removed", remove},
            {"exclusions", collectExclusionsJson()},
        };
    }

    return makeError(QStringLiteral("taste-profile-exclude \"kind\" must be track, genre, artist, album, path, any, or pattern"),
                     QStringLiteral("invalid-request"));
}

Json RuntimeIpcV2::rankingConfigJson() const
{
    const RadioProfile &profile = m_core.activeRadioProfile();
    const auto specs = TrackScorer::weightSpecs();
    Json weightsArr = Json::array();
    for (const TrackScorer::WeightSpec &spec : specs) {
        double currentVal = spec.defaultValue;
        TrackScorer::weightValue(profile.weights, spec.key, &currentVal);
        weightsArr.push_back(Json{
            {"key", jsonqt::jstr(spec.key)},
            {"label", jsonqt::jstr(spec.label)},
            {"tooltip", jsonqt::jstr(spec.tooltip)},
            {"value", currentVal},
            {"min", spec.minimum},
            {"max", spec.maximum},
            {"default_value", spec.defaultValue},
            {"fallback_only", spec.fallbackOnly},
        });
    }

    const Search::RankConfig searchCfg = m_core.m_database != nullptr
        ? Search::RankConfig::fromJsonString(m_core.m_database->setting("search.ranking"))
        : Search::RankConfig::defaultConfig();
    const Json searchJson = searchCfg.toJson();

    return Json{
        {"active_profile", profile.name},
        {"can_undo", m_core.canUndoRadioProfile()},
        {"can_redo", m_core.canRedoRadioProfile()},
        {"weights", std::move(weightsArr)},
        {"rules", jsonqt::fieldArray(searchJson, "rules")},
        {"excludes", jsonqt::fieldArray(searchJson, "excludes")},
    };
}

Json RuntimeIpcV2::handleRankingConfigGet()
{
    return rankingConfigJson();
}

Json RuntimeIpcV2::handleRankingConfigSet(const Json &args)
{
    const bool reset = jsonqt::boolField(args, "reset", false);
    if (reset) {
        m_core.resetActiveRadioProfile();
        if (m_core.m_database != nullptr) {
            m_core.m_database->setSetting("search.ranking",
                                          Search::RankConfig::defaultConfig().toJsonString());
        }
    }

    if (const Json *rawWeights = jsonqt::findField(args, "weights")) {
        RadioProfile updated = m_core.activeRadioProfile();
        const auto specs = TrackScorer::weightSpecs();
        std::unordered_map<std::string, TrackScorer::WeightSpec> specByKey;
        for (const auto &s : specs) specByKey.emplace(s.key, s);

        auto applyEntry = [&](const QString &key, const Json &val) -> QString {
            const std::string keyStd = key.toStdString();
            const auto it = specByKey.find(keyStd);
            if (it == specByKey.end()) {
                return QStringLiteral("Unknown ranking weight key: %1").arg(key);
            }
            if (!val.is_number()) {
                return QStringLiteral("Ranking weight \"%1\" must be numeric").arg(key);
            }
            const double num = val.get<double>();
            if (!std::isfinite(num)) {
                return QStringLiteral("Ranking weight \"%1\" must be finite").arg(key);
            }
            const double clamped = std::clamp(num, it->second.minimum, it->second.maximum);
            TrackScorer::setWeightValue(updated.weights, keyStd, clamped);
            return {};
        };

        if (rawWeights->is_object()) {
            for (auto it = rawWeights->begin(); it != rawWeights->end(); ++it) {
                const QString err = applyEntry(QString::fromStdString(it.key()), it.value());
                if (!err.isEmpty()) return makeError(err, QStringLiteral("invalid-request"));
            }
        } else if (rawWeights->is_array()) {
            for (const Json &item : *rawWeights) {
                const QString err = applyEntry(jsonqt::qstr(item, "key"),
                                               jsonqt::fieldValue(item, "value"));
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
        && (jsonqt::hasField(args, "rules") || jsonqt::hasField(args, "excludes"))) {
        Search::RankConfig current = Search::RankConfig::fromJsonString(
            m_core.m_database->setting("search.ranking"));
        Json merged = current.toJson();
        if (const Json *rulesVal = jsonqt::findField(args, "rules"); rulesVal && rulesVal->is_array()) {
            merged["rules"] = *rulesVal;
        }
        if (const Json *excludesVal = jsonqt::findField(args, "excludes"); excludesVal && excludesVal->is_array()) {
            merged["excludes"] = *excludesVal;
        }
        const Search::RankConfig parsed = Search::RankConfig::fromJson(merged);
        if (!m_core.m_database->setSetting("search.ranking", parsed.toJsonString())) {
            return makeError(QString::fromStdString(m_core.m_database->lastError()));
        }
    }

    if (reset || jsonqt::hasField(args, "rules") || jsonqt::hasField(args, "excludes")) {
        refreshSearchRanking();
        publishDomainEvent(QStringLiteral("search"), {QStringLiteral("ranking")});
    }
    if (reset || jsonqt::hasField(args, "weights")) {
        publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("weights")});
    }
    return rankingConfigJson();
}

void RuntimeIpcV2::replyWithGenreCurationStatus(IpcServer::Reply reply)
{
    struct GenreSnapshot {
        std::vector<GenreCuration::ReportRow> rows;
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
            for (const auto &[k, v] : settings.aliases) {
                snap.aliases.insert(QString::fromStdString(k), QString::fromStdString(v));
            }
            for (const auto &g : settings.ignored) {
                snap.ignored.insert(QString::fromStdString(g));
            }
            return snap;
        },
        [ctx, sharedReply](Async::Result<GenreSnapshot> res) mutable {
            if (!*sharedReply) return;
            if (!res.ok() || !res.value) {
                (*sharedReply)(makeError(res.error.message.empty() ? QStringLiteral("Genre curation read failed")
                                                                   : QString::fromStdString(res.error.message)));
                return;
            }
            const GenreSnapshot &snap = *res.value;
            Json genresArr = Json::array();
            for (const GenreCuration::ReportRow &row : snap.rows) {
                const QString qGenre = QString::fromStdString(row.genre);
                const QString qCanonical = QString::fromStdString(row.canonical);
                const QString aliasOf = snap.aliases.value(qGenre);
                const bool hidden = snap.ignored.contains(qCanonical) || snap.ignored.contains(qGenre);
                genresArr.push_back(Json{
                    {"name", row.genre},
                    {"track_count", row.df},
                    {"alias_of", jsonqt::jstr(aliasOf)},
                    {"canonical", row.canonical},
                    {"hidden", hidden},
                    {"status", row.status},
                    {"idf", std::round(row.idf * 1000.0) / 1000.0},
                    {"sample_artists", row.sampleArtists},
                    {"flags", row.flags},
                });
            }

            QStringList aliasKeys = snap.aliases.keys();
            std::sort(aliasKeys.begin(), aliasKeys.end());
            Json aliasesArr = Json::array();
            for (const QString &from : aliasKeys) {
                aliasesArr.push_back(Json{
                    {"from", jsonqt::jstr(from)},
                    {"to", jsonqt::jstr(snap.aliases.value(from))},
                });
            }

            QStringList hiddenList = snap.ignored.values();
            std::sort(hiddenList.begin(), hiddenList.end());
            (*sharedReply)(Json{
                {"genres", std::move(genresArr)},
                {"aliases", std::move(aliasesArr)},
                {"hidden", jsonqt::toJsonStringArray(hiddenList)},
                {"tagged_track_total", snap.taggedTrackTotal},
            });
        });
}

Json RuntimeIpcV2::handleGenreCurationStatus()
{
    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
        return makeError(QStringLiteral("Deferred IPC reply is unavailable"));
    }
    replyWithGenreCurationStatus(std::move(reply));
    return Json::object();
}

Json RuntimeIpcV2::handleGenreCurationSet(const Json &args)
{
    const QString action = jsonqt::qstr(args, "action").trimmed().toLower();
    const QString genre = jsonqt::qstr(args, "genre").trimmed();
    const QString target = jsonqt::qstr(args, "target").trimmed();

    if (action != QLatin1String("alias") && action != QLatin1String("unalias")
        && action != QLatin1String("hide") && action != QLatin1String("unhide")
        && action != QLatin1String("reset")) {
        return makeError(QStringLiteral("genre-curation-set \"action\" must be alias, unalias, hide, unhide, or reset"),
                         QStringLiteral("invalid-request"));
    }

    QVector<muzaiten::domain::GenreSettingsEdit> edits;
    if (action == QLatin1String("alias")) {
        const auto valid = GenreCuration::validateAlias(genre.toStdString(), target.toStdString());
        if (!valid.ok()) {
            return makeError(QString::fromStdString(valid.error), QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{
            valid.aliasFolded, valid.canonicalFolded, {}});
    } else if (action == QLatin1String("unalias")) {
        const std::string folded = GenreTags::folded(genre.toStdString());
        if (folded.empty()) {
            return makeError(QStringLiteral("genre-curation-set unalias requires \"genre\""),
                             QStringLiteral("invalid-request"));
        }
        edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
    } else if (action == QLatin1String("hide") || action == QLatin1String("unhide")) {
        const std::string folded = GenreTags::folded(genre.toStdString());
        if (folded.empty()) {
            return makeError(QStringLiteral("genre-curation-set %1 requires \"genre\"").arg(action),
                             QStringLiteral("invalid-request"));
        }
        const bool hide = action == QLatin1String("hide");
        edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, hide, hide});
    } else if (action == QLatin1String("reset")) {
        const std::string folded = GenreTags::folded(genre.toStdString());
        if (!folded.empty()) {
            edits.push_back(muzaiten::domain::EditGenreAlias{folded, std::nullopt, {}});
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{folded, false, false});
        }
    }

    auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply() : IpcServer::Reply{};
    if (!reply) {
        if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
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
                        (*sharedReply)(makeError(res.error.message.empty()
                                                     ? QStringLiteral("Failed to read genre settings")
                                                     : QString::fromStdString(res.error.message)));
                        return;
                    }
                    QVector<muzaiten::domain::GenreSettingsEdit> clearEdits;
                    for (const auto &[k, v] : res.value->aliases) {
                        clearEdits.push_back(muzaiten::domain::EditGenreAlias{k, std::nullopt, {}});
                    }
                    for (const std::string &g : res.value->ignored) {
                        clearEdits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
                    }
                    runCoreEdits(std::move(clearEdits), std::move(*sharedReply));
                });
            return Json::object();
        }
        runCoreEdits(std::move(edits), std::move(reply));
        return Json::object();
    }

    if (m_core.m_database == nullptr) {
        reply(makeError(QStringLiteral("Library database is unavailable")));
        return Json::object();
    }
    if (action == QLatin1String("reset") && edits.isEmpty()) {
        const auto current = GenreCuration::legacySettings(*m_core.m_database);
        for (const auto &[k, v] : current.aliases) {
            edits.push_back(muzaiten::domain::EditGenreAlias{k, std::nullopt, {}});
        }
        for (const std::string &g : current.ignored) {
            edits.push_back(muzaiten::domain::EditIgnoredRadioGenre{g, false, false});
        }
    }
    for (const auto &edit : edits) {
        std::string errStd;
        (void)GenreCuration::editLegacySettings(*m_core.m_database, edit, errStd);
        if (!errStd.empty()) {
            reply(makeError(QString::fromStdString(errStd)));
            return Json::object();
        }
    }
    publishDomainEvent(QStringLiteral("library"), {QStringLiteral("genres")});
    publishDomainEvent(QStringLiteral("radio"), {QStringLiteral("genres")});
    replyWithGenreCurationStatus(std::move(reply));
    return Json::object();
}

// ============================================================================
// 11. Audio Analysis & Semantic Search
// ============================================================================

