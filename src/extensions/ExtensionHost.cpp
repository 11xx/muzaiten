#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionMediaResolver.h"
#include "extensions/ExtensionOutbox.h"
#include "extensions/ExtensionProcess.h"
#include "app/AppPaths.h"
#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "player/PlaybackSessionEvent.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <algorithm>
#include <map>
#include <vector>

namespace {
qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
QString approvalKey(const QString &id) { return QStringLiteral("extensions/approval/") + id; }
QJsonObject failure(const QString &error) { return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}}; }
QString plainText(const QString &text)
{
    static const QRegularExpression url(QStringLiteral("(?:https?|file)://[^\\s]+"), QRegularExpression::CaseInsensitiveOption);
    QString safe = text.left(4096);
    safe.replace(url, QStringLiteral("[redacted URL]"));
    return safe;
}
}
class ExtensionHost::Impl {
public:
    struct Entry {
        ExtensionManifest manifest;
        ExtensionProcess *process = nullptr;
        bool enabled = false, fetching = false, ackWriting = false, blocked = false;
        bool backlogNotice = false;
        qint64 retryAt = 0, idleSince = 0, lastSent = 0, lastAck = 0, ackWanted = 0;
        int pendingWrites = 0;
        quint64 generation = 0;
        QVector<qint64> crashes;
        QSet<qint64> delivered;
        QSet<qint64> acknowledgedDelivered;
    };
    ExtensionHost *q;
    Paths paths;
    SettingsStore &settings;
    ExtensionOutbox outbox;
    ExtensionMediaResolver mediaResolver;
    std::map<QString, Entry> entries;
    QHash<Async::RequestId, QString> requests;
    Async::RequestId nextRequest = 0;
    QString error;
    bool initialized = false, backlogsLoaded = false, shuttingDown = false, refreshPending = false, outboxClosed = false;
    QTimer maintenance, shutdownTimer;
    std::vector<std::function<void(bool)>> shutdownDone;
    qint64 shutdownDeadline = 0;

    Impl(ExtensionHost *owner, Paths p, SettingsStore &store)
        : q(owner), paths(std::move(p)), settings(store), outbox(paths.outboxPath),
          mediaResolver([this](QString id, QString method, QJsonObject params, auto done) {
              return request(id, method, params, std::move(done));
          }, [this](auto id) { cancel(id); })
    {
        for (auto manifest : ExtensionManifestReader::discover(paths.manifestDirs)) {
            Entry entry;
            entry.manifest = std::move(manifest);
            auto &status = entry.manifest.status;
            const QString approved = settings.setting(approvalKey(status.id));
            entry.enabled = !approved.isEmpty() && entry.manifest.valid;
            if (entry.enabled) status.state = approved.toLatin1() == entry.manifest.fingerprint
                ? ExtensionStatus::State::Stopped : ExtensionStatus::State::NeedsApproval;
            entries.emplace(status.id, std::move(entry));
        }
        maintenance.setInterval(1000);
        QObject::connect(&maintenance, &QTimer::timeout, q, [this] { tick(); });
        maintenance.start();
        QObject::connect(&shutdownTimer, &QTimer::timeout, q, [this] { checkShutdown(); });
        outbox.initialize([this](bool ok, QString problem) {
            initialized = ok;
            if (!ok) storageFailure(problem);
            else refresh();
        });
    }
    Entry *find(const QString &id)
    {
        const auto it = entries.find(id);
        return it == entries.end() ? nullptr : &it->second;
    }
    void storageFailure(const QString &problem)
    {
        error = problem;
        for (auto &[id, entry] : entries) entry.manifest.status.lastError = problem;
        emit q->notice(problem, 12000);
        emit q->extensionsChanged();
    }
    void refresh()
    {
        if (!initialized || refreshPending || shuttingDown) return;
        refreshPending = true;
        outbox.backlogs([this](QVector<ExtensionBacklog> values, QString problem) {
            refreshPending = false;
            if (!problem.isEmpty()) { storageFailure(problem); return; }
            for (auto &[id, entry] : entries) {
                entry.manifest.status.outboxBacklog = 0;
                entry.manifest.status.oldestUnackedMs = 0;
            }
            for (const auto &value : values) {
                auto *entry = find(value.extension);
                if (!entry) {
                    Entry missing;
                    missing.manifest.status.id = value.extension;
                    missing.manifest.status.name = value.extension;
                    missing.manifest.status.state = ExtensionStatus::State::Refused;
                    missing.manifest.status.message = QStringLiteral("Extension is uninstalled; retained reports await reinstallation");
                    entries.emplace(value.extension, std::move(missing));
                    entry = find(value.extension);
                    emit q->notice(QStringLiteral("Reports are retained for an uninstalled extension"), 12000);
                }
                entry->manifest.status.outboxBacklog = value.count;
                entry->manifest.status.oldestUnackedMs = value.oldestMs;
            }
            backlogsLoaded = true;
            emit q->extensionsChanged();
            if (!shuttingDown) tick();
        });
    }
    bool eligible(Entry &entry)
    {
        return entry.enabled && entry.manifest.valid && !entry.blocked && !shuttingDown
            && entry.manifest.status.state != ExtensionStatus::State::NeedsApproval
            && entry.manifest.status.state != ExtensionStatus::State::Refused
            && entry.retryAt <= now();
    }
    bool start(Entry &entry)
    {
        if (!eligible(entry)) return false;
        if (entry.process && entry.process->running()) return true;
        const auto reread = ExtensionManifestReader::read(entry.manifest.path);
        if (!reread.valid || reread.fingerprint != entry.manifest.fingerprint
            || settings.setting(approvalKey(entry.manifest.status.id)).toLatin1() != reread.fingerprint) {
            entry.manifest.status.state = ExtensionStatus::State::NeedsApproval;
            entry.manifest.status.message = QStringLiteral("Manifest or executable changed; explicit approval is required");
            if (entry.manifest.status.outboxBacklog > 0)
                emit q->notice(QStringLiteral("Extension changed or was removed; pending reports are retained"), 12000);
            emit q->extensionsChanged();
            return false;
        }
        if (entry.process) { entry.process->deleteLater(); entry.process = nullptr; }
        const QString id = entry.manifest.status.id;
        entry.delivered.clear(); entry.acknowledgedDelivered.clear();
        entry.lastSent = entry.lastAck = entry.ackWanted = 0;
        entry.fetching = entry.ackWriting = false;
        const auto generation = ++entry.generation;
        auto *process = new ExtensionProcess(entry.manifest,
            QDir(paths.dataRoot).filePath(id), QDir(paths.stateRoot).filePath(id), QDir(paths.cacheRoot).filePath(id), q);
        entry.process = process;
        entry.manifest.status.state = ExtensionStatus::State::Starting;
        process->becameReady = [this, id, generation] {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            current->manifest.status.state = ExtensionStatus::State::Ready;
            current->manifest.status.message.clear();
            current->idleSince = now();
            emit q->extensionsChanged();
            deliver(id);
        };
        process->stopped = [this, id, generation](QString reason, bool crashed) {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            current->fetching = false;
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
                if (current->blocked) emit q->notice(QStringLiteral("An extension stopped after repeated failures"), 12000);
            } else if (!current->blocked) current->manifest.status.state = current->enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
            emit q->extensionsChanged();
            if (shuttingDown) checkShutdown();
        };
        process->acknowledged = [this, id, generation](qint64 seq) { acknowledge(id, generation, seq); };
        process->statusChanged = [this, id, generation](QString state, QString) {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            current->manifest.status.state = state == QStringLiteral("ready") ? ExtensionStatus::State::Ready : ExtensionStatus::State::NeedsAttention;
            current->manifest.status.message = state == QStringLiteral("ready") ? QString() : QStringLiteral("Extension needs attention");
            emit q->extensionsChanged();
        };
        emit q->extensionsChanged();
        return process->start();
    }
    Async::RequestId request(const QString &id, const QString &method, const QJsonObject &params,
                             std::function<void(Async::Result<QJsonObject>)> done)
    {
        const auto requestId = ++nextRequest;
        auto *entry = find(id);
        const QString capability = method == QStringLiteral("actions.invoke") ? QStringLiteral("actions") : method;
        if (!entry || !entry->manifest.status.capabilities.contains(capability) || !start(*entry)) {
            QTimer::singleShot(0, q, [requestId, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension is unavailable or needs approval")}});
            });
            return requestId;
        }
        requests.insert(requestId, id);
        entry->idleSince = now();
        entry->process->request(requestId, method, params, 8000, [this, requestId, done = std::move(done)](auto result) mutable {
            requests.remove(requestId);
            done(std::move(result));
        });
        return requestId;
    }
    void cancel(Async::RequestId requestId)
    {
        auto *entry = find(requests.value(requestId));
        if (entry && entry->process) entry->process->cancel(requestId);
    }
    void deliver(const QString &id)
    {
        auto *entry = find(id);
        if (!initialized || !entry || !eligible(*entry) || !entry->process || !entry->process->ready()
            || entry->fetching || entry->ackWriting || entry->delivered.size() >= 256
            || !entry->manifest.status.capabilities.contains(QStringLiteral("playback.report"))) return;
        entry->fetching = true;
        const auto generation = entry->generation;
        outbox.pending(id, entry->lastSent, 256 - static_cast<int>(entry->delivered.size()),
            [this, id, generation](QVector<ExtensionOutboxEvent> events, QString problem) {
                auto *current = find(id);
                if (!current || current->generation != generation) return;
                current->fetching = false;
                if (!problem.isEmpty()) { storageFailure(problem); return; }
                if (!eligible(*current) || !current->process || !current->process->ready()) return;
                for (const auto &event : events) {
                    if (!current->process->sendEvent(event.sequence, event.data)) break;
                    current->delivered.insert(event.sequence);
                    current->lastSent = event.sequence;
                    current->idleSince = now();
                }
            });
    }
    void acknowledge(const QString &id, quint64 generation, qint64 seq)
    {
        auto *entry = find(id);
        if (!entry || entry->generation != generation) return;
        if (seq <= entry->lastAck && entry->acknowledgedDelivered.contains(seq)) return;
        if (!entry->delivered.contains(seq)) {
            entry->manifest.status.lastError = QStringLiteral("extension_invalid_ack");
            entry->blocked = true;
            entry->manifest.status.state = ExtensionStatus::State::Refused;
            entry->process->stop();
            emit q->notice(QStringLiteral("Extension acknowledged a report it was not delivered"), 12000);
            emit q->extensionsChanged();
            return;
        }
        entry->ackWanted = std::max(entry->ackWanted, seq);
        if (entry->ackWriting) return;
        writeAck(id, generation);
    }
    void writeAck(const QString &id, quint64 generation)
    {
        auto *entry = find(id);
        if (!entry || entry->generation != generation || shuttingDown) return;
        entry->ackWriting = true;
        const auto seq = entry->ackWanted;
        outbox.acknowledge(id, seq, [this, id, generation, seq](bool ok, QString problem) {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            current->ackWriting = false;
            if (!ok) { storageFailure(problem); return; }
            current->lastAck = seq;
            for (auto it = current->delivered.begin(); it != current->delivered.end();) {
                if (*it <= seq) {
                    current->acknowledgedDelivered.insert(*it);
                    it = current->delivered.erase(it);
                } else ++it;
            }
            while (current->acknowledgedDelivered.size() > 256)
                current->acknowledgedDelivered.erase(std::min_element(current->acknowledgedDelivered.begin(), current->acknowledgedDelivered.end()));
            refresh();
            if (current->ackWanted > seq) writeAck(id, generation); else deliver(id);
        });
    }
    void tick()
    {
        if (shuttingDown) return;
        for (auto &[id, entry] : entries) {
            auto &status = entry.manifest.status;
            if (status.oldestUnackedMs > 0 && now() - status.oldestUnackedMs > 24LL * 60 * 60 * 1000 && !entry.backlogNotice) {
                entry.backlogNotice = true;
                emit q->notice(QStringLiteral("An extension has reports pending for more than 24 hours"), 12000);
            }
            if (status.outboxBacklog > 0 && eligible(entry)) { start(entry); deliver(id); }
            if (entry.process && entry.process->ready() && entry.process->idle() && status.outboxBacklog == 0
                && entry.pendingWrites == 0 && entry.delivered.isEmpty() && now() - entry.idleSince > 600000)
                entry.process->stop();
        }
    }
    void finishShutdown(bool clean)
    {
        shutdownTimer.stop();
        auto callbacks = std::move(shutdownDone);
        for (auto &done : callbacks) if (done) done(clean);
    }
    void checkShutdown()
    {
        if (shutdownDone.empty()) return;
        bool running = false;
        for (auto &[id, entry] : entries) if (entry.process && entry.process->running()) running = true;
        if (outboxClosed && !running) { finishShutdown(true); return; }
        if (now() >= shutdownDeadline) {
            emit q->notice(QStringLiteral("Extension shutdown exceeded its budget; retained reports will recover on restart"), 12000);
            finishShutdown(false);
        }
    }
};

ExtensionHost::Paths ExtensionHost::defaultPaths()
{
    Paths paths;
    QString root = qApp ? qApp->property("muzaiten.stateRoot").toString().trimmed() : QString();
    if (root.isEmpty()) root = qEnvironmentVariable("MUZAITEN_STATE_ROOT").trimmed();
    if (root.isEmpty() && ((qApp && qApp->property("muzaiten.devState").toBool()) || qEnvironmentVariableIsSet("MUZAITEN_DEV_STATE")))
        root = QDir(QStringLiteral("dev-state")).absolutePath();
    paths.dataRoot = QDir(AppPaths::dataDir()).filePath(QStringLiteral("extensions-data"));
    paths.stateRoot = QDir(AppPaths::stateDir()).filePath(QStringLiteral("extensions"));
    paths.cacheRoot = QDir(AppPaths::cacheDir()).filePath(QStringLiteral("extensions"));
    paths.outboxPath = QDir(AppPaths::stateDir()).filePath(QStringLiteral("extensions.sqlite"));
    paths.manifestDirs.append(root.isEmpty() ? QDir(AppPaths::dataDir()).filePath(QStringLiteral("extensions"))
                                            : QDir(root).filePath(QStringLiteral("data/extensions")));
    if (root.isEmpty()) {
        const QString system = qEnvironmentVariable("XDG_DATA_DIRS", QStringLiteral("/usr/local/share:/usr/share"));
        for (const auto &dir : system.split(QDir::listSeparator(), Qt::SkipEmptyParts))
            paths.manifestDirs.append(QDir(dir).filePath(QStringLiteral("muzaiten/extensions")));
    }
    paths.manifestDirs.append(qEnvironmentVariable("MUZAITEN_EXTENSIONS_PATH").split(QDir::listSeparator(), Qt::SkipEmptyParts));
    return paths;
}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, QObject *parent)
    : QObject(parent), d(std::make_unique<Impl>(this, std::move(paths), settings)) {}
ExtensionHost::~ExtensionHost() = default;
QVector<ExtensionStatus> ExtensionHost::extensions() const
{
    QVector<ExtensionStatus> statuses;
    for (const auto &[id, entry] : d->entries) {
        auto status = entry.manifest.status;
        status.outboxBacklog += entry.pendingWrites;
        statuses.append(std::move(status));
    }
    return statuses;
}
QString ExtensionHost::lastError() const { return d->error; }
bool ExtensionHost::setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog)
{
    d->error.clear();
    auto *entry = d->find(id);
    if (!entry || d->shuttingDown) { d->error = QStringLiteral("Extension is unavailable"); return false; }
    if (!d->initialized || !d->backlogsLoaded) { d->error = QStringLiteral("Extension report storage is not ready"); return false; }
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->pendingWrites > 0 || !entry->delivered.isEmpty()) && !acknowledgeBacklog) {
        d->error = QStringLiteral("Disabling retains pending reports; acknowledge the backlog explicitly"); return false;
    }
    if (enabled) {
        auto current = ExtensionManifestReader::read(entry->manifest.path);
        if (!current.valid || current.status.id != id) { d->error = QStringLiteral("Extension manifest or executable is invalid"); return false; }
        if (entry->manifest.status.message == QStringLiteral("Duplicate extension identifier")) {
            d->error = QStringLiteral("Duplicate extension identifier"); return false;
        }
        if (entry->enabled && !entry->blocked && current.fingerprint == entry->manifest.fingerprint
            && d->settings.setting(approvalKey(id)).toLatin1() == current.fingerprint) return true;
        if (!d->settings.setSetting(approvalKey(id), QString::fromLatin1(current.fingerprint))) {
            d->error = QStringLiteral("Cannot save extension approval"); return false;
        }
        const auto backlog = entry->manifest.status.outboxBacklog;
        const auto oldest = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(current);
        entry->manifest.status.outboxBacklog = backlog;
        entry->manifest.status.oldestUnackedMs = oldest;
        if (entry->process) entry->process->stop();
        entry->blocked = false; entry->crashes.clear(); entry->retryAt = 0;
    } else if (!d->settings.removeSetting(approvalKey(id))) {
        d->error = QStringLiteral("Cannot save extension disablement"); return false;
    }
    entry->enabled = enabled;
    entry->manifest.status.state = enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
    if (!enabled && entry->process) entry->process->stop();
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->pendingWrites > 0))
        emit notice(QStringLiteral("Extension disabled; pending reports are retained"), 12000);
    emit extensionsChanged();
    d->tick();
    return true;
}
Async::RequestId ExtensionHost::invokeAction(const QString &id, const QString &action, const QJsonObject &input,
                                            std::function<void(Async::Result<ActionResult>)> done)
{
    const auto *entry = d->find(id);
    const bool exists = entry && std::any_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(),
                                           [&](const auto &a) { return a.id == action; });
    if (!exists || QJsonDocument(input).toJson(QJsonDocument::Compact).size() > 16384) {
        const auto request = ++d->nextRequest;
        QTimer::singleShot(0, this, [done = std::move(done), request]() mutable {
            done({request, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_action"), QStringLiteral("Invalid extension action or input")}});
        });
        return request;
    }
    return d->request(id, QStringLiteral("actions.invoke"), {{QStringLiteral("action"), action}, {QStringLiteral("input"), input}},
        [id, done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
            Async::Result<ActionResult> result;
            result.request = reply.request; result.status = reply.status; result.error = reply.error;
            if (reply.ok()) {
                ActionResult actionResult;
                actionResult.kind = reply.value->value(QStringLiteral("kind")).toString();
                bool valid = true;
                if (actionResult.kind == QStringLiteral("message"))
                    actionResult.message = plainText(reply.value->value(QStringLiteral("text")).toString());
                else if (actionResult.kind == QStringLiteral("enqueue") || actionResult.kind == QStringLiteral("play-next") || actionResult.kind == QStringLiteral("play-now")) {
                    const auto items = reply.value->value(QStringLiteral("items")).toArray();
                    valid = reply.value->value(QStringLiteral("items")).isArray() && items.size() <= 5000;
                    for (const auto &value : items) {
                        const auto object = value.toObject();
                        const QString item = object.value(QStringLiteral("item")).toString();
                        Track track;
                        track.title = plainText(object.value(QStringLiteral("title")).toString());
                        if (item.isEmpty() || item.toUtf8().size() > 512 || item.contains(QChar::Null) || track.title.isEmpty()) { valid = false; break; }
                        track.path = MediaRef{id, item}.toUri();
                        track.artistName = plainText(object.value(QStringLiteral("artist")).toString());
                        track.albumArtistName = plainText(object.value(QStringLiteral("album_artist")).toString());
                        track.albumTitle = plainText(object.value(QStringLiteral("album")).toString());
                        track.date = plainText(object.value(QStringLiteral("date")).toString());
                        track.codec = plainText(object.value(QStringLiteral("codec")).toString());
                        track.durationMs = std::max<qint64>(0, object.value(QStringLiteral("duration_ms")).toInteger());
                        track.trackNumber = std::max(0, object.value(QStringLiteral("track_number")).toInt());
                        track.discNumber = std::max(0, object.value(QStringLiteral("disc_number")).toInt());
                        track.sampleRateHz = std::max(0, object.value(QStringLiteral("sample_rate_hz")).toInt());
                        track.bitDepth = std::max(0, object.value(QStringLiteral("bit_depth")).toInt());
                        track.channels = std::max(0, object.value(QStringLiteral("channels")).toInt());
                        actionResult.tracks.append(std::move(track));
                    }
                } else valid = false;
                if (valid) result.value = std::move(actionResult);
                else {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("invalid_action_result"), QStringLiteral("Extension returned an invalid action result")};
                }
            }
            done(std::move(result));
        });
}
void ExtensionHost::cancel(Async::RequestId request) { d->cancel(request); }
MediaResolver &ExtensionHost::resolver() { return d->mediaResolver; }
void ExtensionHost::recordSessionEvent(const PlaybackSessionEvent &event)
{
    if (d->shuttingDown) return;
    const auto ref = MediaRef::fromUri(event.trackPath);
    if (!ref) return;
    auto *entry = d->find(ref->extensionId);
    if (!entry || !entry->manifest.status.capabilities.contains(QStringLiteral("playback.report"))) return;
    auto data = event.toJson();
    data.insert(QStringLiteral("item"), ref->item);
    data.remove(QStringLiteral("track_path"));
    data.remove(QStringLiteral("media_uri"));
    data.insert(QStringLiteral("accounting_method"), QStringLiteral("estimated-rendered-progress"));
    if (data.contains(QStringLiteral("error"))) data.insert(QStringLiteral("error"), QStringLiteral("Playback failed"));
    if (QJsonDocument(event.reportContext).toJson(QJsonDocument::Compact).size() > 4096) {
        d->storageFailure(QStringLiteral("Extension report context exceeds its limit")); return;
    }
    ++entry->pendingWrites;
    d->outbox.append(ref->extensionId, data, [this, id = ref->extensionId](bool ok, QString problem) {
        auto *currentEntry = d->find(id);
        if (currentEntry) --currentEntry->pendingWrites;
        if (!ok) { d->storageFailure(problem); return; }
        d->refresh();
        if (currentEntry && !d->shuttingDown && d->start(*currentEntry)) d->deliver(id);
    });
}
void ExtensionHost::shutdown(std::chrono::milliseconds budget, std::function<void(bool)> done)
{
    if (d->shuttingDown) {
        if (done) d->shutdownDone.push_back(std::move(done));
        d->checkShutdown();
        return;
    }
    d->shuttingDown = true;
    d->maintenance.stop();
    if (done) d->shutdownDone.push_back(std::move(done));
    d->shutdownDeadline = now() + std::max<qint64>(0, budget.count());
    for (auto &[id, entry] : d->entries) if (entry.process) entry.process->stop();
    d->outbox.shutdown([this] { d->outboxClosed = true; d->checkShutdown(); });
    d->shutdownTimer.start(25);
    d->checkShutdown();
}
QJsonObject ExtensionHost::handleIpc(const QString &command, const QJsonObject &args)
{
    if (command == QStringLiteral("extensions-list") || command == QStringLiteral("extensions-status")) {
        QJsonArray values;
        const QString id = args.value(QStringLiteral("id")).toString();
        for (const auto &status : extensions()) if (id.isEmpty() || status.id == id) values.append(extensionStatusJson(status));
        return {{QStringLiteral("ok"), true}, {QStringLiteral("extensions"), values},
                {QStringLiteral("storage_ready"), d->initialized && d->backlogsLoaded}, {QStringLiteral("storage_error"), d->error}};
    }
    const QString id = args.value(QStringLiteral("id")).toString();
    if (command == QStringLiteral("extensions-enable") || command == QStringLiteral("extensions-disable")) {
        if (!setEnabled(id, command == QStringLiteral("extensions-enable"), args.value(QStringLiteral("acknowledge_backlog")).toBool()))
            return failure(lastError());
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-invoke")) {
        const auto *entry = d->find(id);
        const QString action = args.value(QStringLiteral("action")).toString();
        if (!entry || !entry->enabled || entry->blocked) return failure(QStringLiteral("Extension is disabled or unavailable"));
        if (std::none_of(entry->manifest.status.actions.cbegin(), entry->manifest.status.actions.cend(), [&](const auto &a) { return a.id == action; }))
            return failure(QStringLiteral("Unknown extension action"));
        if (args.contains(QStringLiteral("input")) && !args.value(QStringLiteral("input")).isObject())
            return failure(QStringLiteral("Extension input must be an object"));
        const auto request = invokeAction(id, action, args.value(QStringLiteral("input")).toObject(), [this](auto result) {
            if (result.ok()) emit actionReady(std::move(*result.value));
            else emit notice(result.error.message, 10000);
        });
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}, {QStringLiteral("request"), static_cast<qint64>(request)}};
    }
    return failure(QStringLiteral("Unknown extension command"));
}
