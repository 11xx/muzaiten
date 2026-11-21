#include "extensions/ExtensionHost.h"

#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionMediaResolver.h"
#include "extensions/ExtensionOutbox.h"
#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "app/AppPaths.h"
#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "player/PlaybackSessionEvent.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QStringDecoder>
#include <QtConcurrentRun>
#include <algorithm>
#include <limits>
#include <map>
#include <vector>

namespace {
constexpr qsizetype maxConcurrentSignIns = 8;
const QString secretBackendSetting = QStringLiteral("extensions/secret-backend");

ExtensionSecretBackend readSecretBackend(SettingsStore &settings)
{
    const auto saved = settings.setting(secretBackendSetting);
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::SessionMemory))
        return ExtensionSecretBackend::SessionMemory;
    if (saved == extensionSecretBackendName(ExtensionSecretBackend::Passphrase))
        return ExtensionSecretBackend::Passphrase;
    return ExtensionSecretBackend::Keyring;
}

std::optional<ExtensionSecrets::Operation> secretMethod(const QString &method)
{
    using Operation = ExtensionSecrets::Operation;
    if (method == QStringLiteral("secrets.get")) return Operation::Get;
    if (method == QStringLiteral("secrets.put")) return Operation::Put;
    if (method == QStringLiteral("secrets.delete")) return Operation::Delete;
    return {};
}
std::optional<QString> secretText(QByteArrayView bytes)
{
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless
        | QStringConverter::Flag::ConvertInitialBom);
    QString text = decoder.decode(bytes);
    if (decoder.hasError()) return {};
    return text;
}

qint64 now() { return QDateTime::currentMSecsSinceEpoch(); }
QString approvalKey(const QString &id) { return QStringLiteral("extensions/approval/") + id; }
struct Approval {
    QByteArray fingerprint;
    QStringList capabilities;
    bool enabled = false;
    bool legacy = false;
};
Approval readApproval(const QString &setting)
{
    if (setting.isEmpty()) return {};
    const auto object = QJsonDocument::fromJson(setting.toUtf8()).object();
    if (object.isEmpty()) return {setting.toLatin1(), {}, true, true};
    Approval approval{object.value(QStringLiteral("fingerprint")).toString().toLatin1(), {},
                      object.value(QStringLiteral("enabled")).toBool(), false};
    for (const auto &capability : object.value(QStringLiteral("approved")).toArray())
        approval.capabilities.append(capability.toString());
    return approval;
}
bool saveApproval(SettingsStore &settings, const QString &id, const Approval &approval)
{
    const QJsonObject value{{QStringLiteral("fingerprint"), QString::fromLatin1(approval.fingerprint)},
        {QStringLiteral("approved"), QJsonArray::fromStringList(approval.capabilities)},
        {QStringLiteral("enabled"), approval.enabled}};
    return settings.setSetting(approvalKey(id), QString::fromUtf8(QJsonDocument(value).toJson(QJsonDocument::Compact)));
}
QStringList grantFor(const ExtensionManifest &manifest, const Approval &approval)
{
    if (!manifest.valid || !approval.enabled || manifest.fingerprint != approval.fingerprint) return {};
    QStringList grant = manifest.status.capabilities;
    for (const auto &capability : manifest.status.availableOptional)
        if (!approval.legacy && approval.capabilities.contains(capability)) grant.append(capability);
    return grant;
}
bool workCount(const QJsonValue &value, int &count)
{
    const qint64 number = value.toInteger(-1);
    if (number < 0 || number > std::numeric_limits<int>::max()) return false;
    count = static_cast<int>(number);
    return true;
}
QJsonObject failure(const QString &error) { return {{QStringLiteral("ok"), false}, {QStringLiteral("error"), error}}; }
QString plainText(const QString &text)
{
    static const QRegularExpression url(QStringLiteral("(?:https?|file)://[^\\s]+"), QRegularExpression::CaseInsensitiveOption);
    QString safe = text.left(4096);
    safe.replace(url, QStringLiteral("[redacted URL]"));
    return safe;
}
}
using namespace Qt::StringLiterals;

class ExtensionHost::Impl {
public:
    struct Entry {
        ExtensionManifest manifest;
        ExtensionProcess *process = nullptr;
        ExtensionAuth *signIn = nullptr;
        Approval approval;
        QVector<ExtensionStoredConnection> connections;
        std::optional<ExtensionConnectionRef> binding;
        std::optional<ExtensionConnectionRef> reopenOnly;
        bool reopenRejected = false;
        std::shared_ptr<ExtensionProcess::Incoming> opening;
        std::shared_ptr<std::atomic_bool> secretBinding;
        bool removing = false, allowAfterRemoval = false, waking = false, wakeFailed = false;
        int activeWork = 0;
        bool activeHoldStarted = false;
        QDeadlineTimer activeUntil;
        bool enabled = false, fetching = false, ackWriting = false, blocked = false;
        bool backlogNotice = false;
        qint64 retryAt = 0, idleSince = 0, lastSent = 0, lastAck = 0, ackWanted = 0;
        int pendingWrites = 0, workWrites = 0;
        quint64 generation = 0;
        QVector<qint64> crashes;
        QSet<qint64> delivered;
        QSet<qint64> acknowledgedDelivered;
    };
    struct CataloguePending {
        Async::RequestId id;
        ExtensionCatalogue::Query query;
        ExtensionCatalogue::Reply done;
        std::optional<Async::Result<QJsonObject>> wireReply;
    };
    struct CatalogueNavigation {
        ExtensionCatalogue::Session session;
        quint64 generation = 0;
        QPointer<QObject> owner;
        QMetaObject::Connection destroyed;
        QString method;
        QJsonObject params;
        ExtensionCatalogue::Cursor cursor;
        QString wireCursor;
        std::optional<CataloguePending> pending;
        QVector<ExtensionCatalogue::Artwork> artwork;
    };
    struct CatalogueRoute {
        struct Checked {
            Async::RequestId request;
            std::variant<ExtensionCatalogue::Page, ExtensionCatalogue::Item> content;
            ExtensionCatalogue::Presentation presentation;
        };
        QObject pageOwner, detailOwner;
        QTimer deadline;
        QString extension, destination, account;
        QByteArray fingerprint;
        std::optional<ExtensionCatalogue::Session> session;
        std::optional<quint64> processGeneration;
        quint64 openingSerial = 0;
        quint64 pageSerial = 0, detailSerial = 0;
        std::optional<Checked> page, detail;
    };
    struct ArtworkPending {
        QObject *key;
        QPointer<QObject> owner;
        quint64 navigation;
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Artwork descriptor;
        QString ticket;
        ExtensionArtwork::Reply done;
        std::shared_ptr<ExtensionArtwork::Permit> permit;
        std::shared_ptr<const ExtensionArtwork::Root> root;
        ExtensionArtwork::Image image;
        QTimer *timer;
        bool worker = false;
        std::optional<ExtensionArtwork::Size> rendition;
        QString cancellation;
    };
    ExtensionHost *q;
    Paths paths;
    Timing timing;
    SettingsStore &settings;
    ExtensionOutbox outbox;
    ExtensionSecrets secrets;
    ExtensionMediaResolver mediaResolver;
    std::map<QString, Entry> entries;
    QHash<Async::RequestId, QString> requests;
    QHash<QObject *, CatalogueNavigation> catalogue;
    QHash<QUuid, std::shared_ptr<CatalogueRoute>> catalogueRoutes;
    QHash<Async::RequestId, ArtworkPending> artwork;
    QPointer<muzaiten::domain::DomainCoordinator> catalogueOwner;
    QThreadPool artworkWorker;
    quint64 nextNavigation = 0;
    Async::RequestId nextRequest = 0;
    QString error;
    bool initialized = false, backlogsLoaded = false, shuttingDown = false, refreshPending = false, outboxClosed = false;
    QTimer maintenance, shutdownTimer, wakeTimer;
    std::vector<std::function<void(bool)>> shutdownDone;
    qint64 shutdownDeadline = 0;

    Impl(ExtensionHost *owner, Paths p, SettingsStore &store, Timing limits)
        : q(owner), paths(std::move(p)), timing(limits), settings(store), outbox(paths.outboxPath),
          secrets({paths.profileRoot, paths.configRoot, QFileInfo(paths.outboxPath).absolutePath(),
                   paths.dataRoot}, QFileInfo(paths.outboxPath).absolutePath(), readSecretBackend(settings)),
          mediaResolver([this](QString id, QString method, QJsonObject params, auto done) {
              return request(id, method, params, std::move(done));
          }, [this](auto id) { cancel(id); })
    {
        artworkWorker.setMaxThreadCount(1);
        for (auto manifest : ExtensionManifestReader::discover(paths.manifestDirs)) {
            Entry entry;
            entry.manifest = std::move(manifest);
            auto &status = entry.manifest.status;
            entry.approval = readApproval(settings.setting(approvalKey(status.id)));
            entry.enabled = entry.approval.enabled && entry.manifest.valid;
            status.granted = grantFor(entry.manifest, entry.approval);
            if (entry.enabled) status.state = entry.approval.fingerprint == entry.manifest.fingerprint
                ? ExtensionStatus::State::Stopped : ExtensionStatus::State::NeedsApproval;
            entries.emplace(status.id, std::move(entry));
        }
        secrets.changed = [this] { emit q->extensionsChanged(); };
        secrets.vaultChanged = [this] { emit q->secretVaultChanged(); };
        wakeTimer.setSingleShot(true);
        wakeTimer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&wakeTimer, &QTimer::timeout, q, [this] { serviceWakes(); });
        maintenance.setInterval(timing.maintenanceMs);
        QObject::connect(&maintenance, &QTimer::timeout, q, [this] { tick(); });
        maintenance.start();
        QObject::connect(&shutdownTimer, &QTimer::timeout, q, [this] { checkShutdown(); });
        QObject::connect(q, &ExtensionHost::extensionsChanged, q, [this] {
            for (const auto &route : catalogueRoutes.keys()) advanceCatalogueRoute(route);
        }, Qt::QueuedConnection);
        outbox.initialize([this](bool ok, QString problem) {
            initialized = ok;
            if (!ok) storageFailure(problem);
            else outbox.connections({}, [this](QVector<ExtensionStoredConnection> rows, QString code) {
                if (!code.isEmpty()) {
                    initialized = false;
                    storageFailure(QStringLiteral("Extension connection storage could not be opened"));
                    return;
                }
                for (auto &row : rows) getOrRecordMissing(row.extension).connections.append(std::move(row));
                refresh();
            });
        });
    }
    Entry *find(const QString &id)
    {
        const auto it = entries.find(id);
        return it == entries.end() ? nullptr : &it->second;
    }
    Entry &getOrRecordMissing(const QString &id)
    {
        if (auto *entry = find(id)) return *entry;
        Entry missing;
        missing.manifest.status.id = missing.manifest.status.name = id;
        missing.manifest.status.state = ExtensionStatus::State::Refused;
        missing.manifest.status.message = QStringLiteral("Extension is uninstalled; its local records are retained");
        return entries.emplace(id, std::move(missing)).first->second;
    }
    static const ExtensionStoredConnection *currentConnection(const Entry &entry)
    {
        for (const auto &row : entry.connections) if (!row.status.retired) return &row;
        return nullptr;
    }
    static bool live(const Entry &entry, quint64 generation)
    {
        return entry.enabled && entry.generation == generation && entry.process && entry.process->ready();
    }
    bool signInSlotAvailable() const
    {
        return std::ranges::count_if(entries, [](const auto &pair) {
            return pair.second.signIn && pair.second.signIn->active();
        }) < maxConcurrentSignIns;
    }
    bool signInAvailable(const Entry &entry) const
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
    static void invalidateSignIn(Entry &entry, bool deliver = true)
    {
        if (entry.signIn) entry.signIn->end(ExtensionSignIn::State::Invalidated, deliver);
    }
    ExtensionAuth *ownedSignIn(const QString &id, const QString &owner)
    {
        auto *entry = find(id);
        return entry && entry->signIn && entry->signIn->ownedBy(owner) ? entry->signIn : nullptr;
    }
    static void invalidateSecretBinding(Entry &entry)
    {
        if (entry.secretBinding) *entry.secretBinding = false;
        entry.secretBinding.reset();
    }
    void clearBinding(Entry &entry)
    {
        invalidateCatalogue(entry, u"stale_connection"_s);
        invalidateSignIn(entry, false);
        invalidateSecretBinding(entry);
        entry.binding.reset();
        entry.activeWork = 0;
        entry.manifest.status.readiness.erase(
            std::remove_if(entry.manifest.status.readiness.begin(), entry.manifest.status.readiness.end(),
                [](const auto &status) { return status.connection.has_value(); }),
            entry.manifest.status.readiness.end());
    }
    void invalidateBinding(Entry &entry)
    {
        const auto previous = entry.binding;
        clearBinding(entry);
        if (previous && entry.process) entry.process->retireConnection(*previous);
    }
    bool currentSecretBinding(const Entry &entry, quint64 generation, const ExtensionConnectionRef &ref) const
    {
        const auto *row = currentConnection(entry);
        return !shuttingDown && live(entry, generation) && !entry.opening && !entry.removing && !entry.blocked
            && entry.binding == ref && row && row->status.ref == ref && row->fingerprint == entry.approval.fingerprint
            && entry.approval.enabled && entry.approval.fingerprint == entry.manifest.fingerprint
            && entry.manifest.status.granted.contains(ExtensionSecrets::capability);
    }
    void requestSecret(Entry &entry, quint64 generation, ExtensionSecrets::Operation operation,
                       const QJsonObject &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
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
        const auto slot = params.value(QStringLiteral("slot")).toString();
        const bool put = operation == ExtensionSecrets::Operation::Put;
        if (params.size() != (put ? 4 : 3) || !entry.manifest.secretSlots.contains(slot)) {
            reply({}, QStringLiteral("invalid_secret_request"));
            return;
        }
        QByteArray value;
        if (put) {
            const auto text = params.value(QStringLiteral("value")).toString();
            value = text.toUtf8();
            if (value.isEmpty() || value.size() > ExtensionSecrets::maxValueBytes || secretText(value) != text) {
                ExtensionSecrets::wipe(value);
                reply({}, QStringLiteral("invalid_secret_request"));
                return;
            }
        }

        if (!entry.secretBinding) entry.secretBinding = std::make_shared<std::atomic_bool>(true);
        const auto permit = entry.secretBinding;
        const auto id = entry.manifest.status.id;
        const QDeadlineTimer deadline(incoming->remainingMs(), Qt::PreciseTimer);
        secrets.request(id, entry.approval.fingerprint, ref->id, slot, operation, std::move(value), deadline,
            [incoming, permit] { return *permit && incoming->active(); },
            [this, id, ref = *ref, generation, operation, incoming, permit, reply = std::move(reply)]
            (ExtensionSecrets::Result result, QByteArrayView bytes) {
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
                    const auto text = secretText(bytes);
                    if (!text) { reply({}, QStringLiteral("storage_unavailable")); return; }
                    response.insert(QStringLiteral("value"), *text);
                }
                reply(std::move(response), {});
            });
    }
    void requested(const QString &id, quint64 generation, const QString &method, const QJsonObject &params,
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
        if (method != QStringLiteral("connections.open")) { reply({}, QStringLiteral("unknown_method")); return; }
        if (!entry->manifest.status.granted.contains(QStringLiteral("connections"))) {
            reply({}, QStringLiteral("capability_denied")); return;
        }
        if (!initialized || !backlogsLoaded) { reply({}, QStringLiteral("storage_unavailable")); return; }
        if (entry->opening || entry->removing) { reply({}, QStringLiteral("connection_busy")); return; }
        const auto account = params.value(QStringLiteral("account")).toString();
        const auto name = params.value(QStringLiteral("name")).toString();
        if (account.isEmpty() || account.toUtf8().size() > 512 || account.contains(QChar::Null)
            || name.isEmpty() || name.size() > 80 || name.contains(QChar::Null)) {
            reply({}, QStringLiteral("invalid_connection")); return;
        }
        if ((params.contains(QStringLiteral("connection")) || params.contains(QStringLiteral("generation")))
            && (!entry->binding || ExtensionConnectionRef::read(params) != entry->binding)) {
            reply({}, QStringLiteral("stale_connection")); return;
        }
        entry->opening = incoming;
        invalidateCatalogue(*entry, u"stale_connection"_s);
        invalidateSecretBinding(*entry);
        invalidateSignIn(*entry);
        emit q->extensionsChanged();
        ExtensionConnectionOperation operation;
        operation.kind = ExtensionConnectionOperation::Kind::Open;
        operation.extension = id;
        operation.fingerprint = entry->manifest.fingerprint;
        operation.accountHash = QCryptographicHash::hash(account.toUtf8(), QCryptographicHash::Sha256);
        operation.allowAfterRemoval = entry->allowAfterRemoval;
        if (entry->reopenOnly) operation.reopenOnly = entry->binding ? entry->binding : entry->reopenOnly;
        operation.stillRequested = [incoming] { return incoming->active(); };
        outbox.connections(std::move(operation), [this, id, generation, incoming, reply = std::move(reply)](auto rows, QString code) {
            auto *updated = find(id);
            if (!updated) return;
            if (updated->opening == incoming) updated->opening.reset();
            if (code.isEmpty()) {
                updated->connections = std::move(rows);
                const auto *row = currentConnection(*updated);
                const bool current = row && row->fingerprint == updated->manifest.fingerprint;
                if (current && live(*updated, generation) && updated->binding && updated->binding != row->status.ref)
                    invalidateBinding(*updated);
                if (current && live(*updated, generation) && incoming->active()) {
                    updated->allowAfterRemoval = false;
                    updated->binding = row->status.ref;
                    reply(row->status.ref.toJson(), {});
                }
                emit q->extensionsChanged();
            } else {
                if (live(*updated, generation) && updated->reopenOnly && code == u"stale_connection"_s) {
                    updated->reopenRejected = true;
                    emit q->extensionsChanged();
                }
                reply({}, code);
                if (code == QStringLiteral("storage_unavailable"))
                    storageFailure(QStringLiteral("Extension connection could not be saved"));
            }
            scheduleWakes();
        });
    }
    void notified(const QString &id, quint64 generation, const QString &name, const QJsonObject &data)
    {
        auto *entry = find(id);
        if (!entry || !live(*entry, generation) || shuttingDown) return;
        auto &status = entry->manifest.status;
        const auto ref = ExtensionConnectionRef::read(data);
        const bool scoped = data.contains(QStringLiteral("connection")) || data.contains(QStringLiteral("generation"));
        if (scoped && (!ref || ref != entry->binding || entry->removing)) return;
        if (name == QStringLiteral("status")) {
            const auto stateName = data.value(QStringLiteral("state")).toString();
            if (!data.contains(QStringLiteral("capability"))) {
                if (scoped) return;
                const bool ready = stateName == QStringLiteral("ready");
                status.state = ready ? ExtensionStatus::State::Ready : ExtensionStatus::State::NeedsAttention;
                status.message = ready ? QString() : QStringLiteral("Extension needs attention");
            } else {
                const auto cap = data.value(QStringLiteral("capability")).toString();
                const auto state = ExtensionReadiness::parseState(stateName);
                if (!state || !status.granted.contains(cap)) return;
                auto reason = data.value(QStringLiteral("reason")).toString();
                if (reason != QStringLiteral("storage_unavailable") && reason != QStringLiteral("upstream_unavailable")) reason.clear();
                const ExtensionReadiness value{cap, *state, ref, reason};
                for (auto &known : status.readiness) {
                    if (known.capability == cap && known.connection == ref) {
                        known = value;
                        serviceReadinessChanged(*entry, cap);
                        if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                            entry->signIn->end(ExtensionSignIn::State::Unavailable);
                        emit q->extensionsChanged();
                        return;
                    }
                }
                status.readiness.append(value);
                serviceReadinessChanged(*entry, cap);
                if (cap == ExtensionSignIn::capability && !signInAvailable(*entry) && entry->signIn)
                    entry->signIn->end(ExtensionSignIn::State::Unavailable);
            }
            emit q->extensionsChanged();
            return;
        }
        if (!ref || !status.granted.contains(QStringLiteral("work.status"))) return;
        ExtensionWorkStatus work;
        int pending = 0, unknown = 0;
        if (!workCount(data.value(QStringLiteral("active")), work.active)
            || !workCount(data.value(QStringLiteral("pending")), pending)) return;
        work.pending = pending;
        if (data.contains(QStringLiteral("unknown"))) {
            if (!workCount(data.value(QStringLiteral("unknown")), unknown) || unknown > pending) return;
            work.unknown = unknown;
        }
        const auto wake = data.value(QStringLiteral("next_wake_ms"));
        if (!wake.isUndefined() && !wake.isNull() && !extensionPositiveInteger(wake, work.nextWakeMs)) return;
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
            emit q->extensionsChanged();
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
            emit q->extensionsChanged();
            scheduleWakes();
        });
    }
    void updateActive(Entry &entry, int active)
    {
        // A continuous positive count cannot keep an otherwise idle helper alive indefinitely.
        if (!entry.activeHoldStarted && active > 0) {
            entry.activeHoldStarted = true;
            entry.activeUntil = QDeadlineTimer(timing.activeWorkMs);
        }
        entry.activeWork = active;
    }
    bool removeConnection(Entry &entry, const ExtensionConnectionRef &ref)
    {
        const auto *row = currentConnection(entry);
        if (!row || row->status.ref != ref || entry.opening || entry.removing || !initialized || shuttingDown) return false;
        entry.removing = true;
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
            if (updated->binding == ref) invalidateBinding(*updated);
            emit q->extensionsChanged();
            scheduleWakes();
        });
        scheduleWakes();
        return true;
    }
    qint64 wakeNow() const { return timing.wakeClock ? timing.wakeClock() : now(); }
    qint64 wakeAt(const Entry &entry) const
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
    void scheduleWakes()
    {
        qint64 earliest = 0;
        for (const auto &[id, entry] : entries) {
            const qint64 when = wakeAt(entry);
            if (when && (!earliest || when < earliest)) earliest = when;
        }
        if (!earliest) { wakeTimer.stop(); return; }
        wakeTimer.start(static_cast<int>(std::clamp<qint64>(earliest - wakeNow(), 0, std::numeric_limits<int>::max())));
    }
    void serviceWakes()
    {
        for (auto &[id, entry] : entries) {
            const qint64 when = wakeAt(entry);
            if (!when || when > wakeNow() || !start(entry)) continue;
            if (entry.process->ready()) consumeWake(entry);
        }
        scheduleWakes();
    }
    void consumeWake(Entry &entry)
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
                emit q->extensionsChanged();
            } else if (code == QStringLiteral("storage_unavailable")) {
                updated->wakeFailed = true;
                storageFailure(QStringLiteral("Extension wake could not be saved"));
            }
            scheduleWakes();
        });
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
                if (!find(value.extension)) emit q->notice(QStringLiteral("Reports are retained for an uninstalled extension"), 12000);
                auto &entry = getOrRecordMissing(value.extension);
                entry.manifest.status.outboxBacklog = value.count;
                entry.manifest.status.oldestUnackedMs = value.oldestMs;
            }
            backlogsLoaded = true;
            emit q->extensionsChanged();
            if (!shuttingDown) { tick(); scheduleWakes(); }
        });
    }
    bool eligible(Entry &entry)
    {
        return entry.enabled && entry.manifest.valid && !entry.blocked && !shuttingDown
            && entry.manifest.status.state != ExtensionStatus::State::NeedsApproval
            && entry.manifest.status.state != ExtensionStatus::State::Refused
            && entry.retryAt <= now();
    }
    bool start(Entry &entry, std::optional<ExtensionConnectionRef> reopenOnly = {})
    {
        if (!eligible(entry)) return false;
        if (entry.process && entry.process->running()) return true;
        const auto reread = ExtensionManifestReader::read(entry.manifest.path);
        if (!reread.valid || reread.fingerprint != entry.manifest.fingerprint
            || readApproval(settings.setting(approvalKey(entry.manifest.status.id))).fingerprint != reread.fingerprint) {
            entry.manifest.status.granted.clear();
            entry.manifest.status.state = ExtensionStatus::State::NeedsApproval;
            entry.manifest.status.message = QStringLiteral("Manifest or executable changed; explicit approval is required");
            if (entry.manifest.status.outboxBacklog > 0)
                emit q->notice(QStringLiteral("Extension changed or was removed; pending reports are retained"), 12000);
            emit q->extensionsChanged();
            return false;
        }
        if (entry.process) { entry.process->deleteLater(); entry.process = nullptr; }
        entry.reopenOnly = std::move(reopenOnly);
        entry.reopenRejected = false;
        const QString id = entry.manifest.status.id;
        clearBinding(entry);
        entry.activeHoldStarted = false;
        entry.activeUntil = {};
        entry.manifest.status.readiness.clear();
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
            scheduleWakes();
            deliver(id);
        };
        process->stopped = [this, id, generation](QString reason, bool crashed) {
            auto *current = find(id);
            if (!current || current->generation != generation) return;
            current->fetching = false;
            current->opening.reset();
            invalidateCatalogue(*current, reason == u"extension_protocol_error"_s
                ? u"invalid_catalogue_reply"_s : u"extension_unavailable"_s, false);
            clearBinding(*current);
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
                if (current->blocked) emit q->notice(QStringLiteral("An extension stopped after repeated failures"), 12000);
            } else if (!current->blocked) current->manifest.status.state = current->enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
            emit q->extensionsChanged();
            scheduleWakes();
            if (shuttingDown) checkShutdown();
        };
        process->acknowledged = [this, id, generation](qint64 seq) { acknowledge(id, generation, seq); };
        process->notified = [this, id, generation](QString name, QJsonObject data) {
            notified(id, generation, name, data);
        };
        process->requested = [this, id, generation](QString method, QJsonObject params, auto incoming, auto reply) {
            requested(id, generation, method, params, incoming, std::move(reply));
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
        if (!entry || !entry->manifest.status.granted.contains(capability)
            || (entry->binding && (entry->opening || entry->removing)) || !start(*entry)) {
            QTimer::singleShot(0, q, [requestId, done = std::move(done)]() mutable {
                done({requestId, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension is unavailable or needs approval")}});
            });
            return requestId;
        }
        requests.insert(requestId, id);
        entry->idleSince = now();
        if (entry->activeWork == 0) entry->activeHoldStarted = false;
        auto scoped = params;
        if (entry->binding) {
            const auto context = entry->binding->toJson();
            for (auto it = context.begin(); it != context.end(); ++it) scoped.insert(it.key(), it.value());
        }
        entry->process->request(requestId, method, scoped, 8000, [this, requestId, done = std::move(done)](auto result) mutable {
            requests.remove(requestId);
            done(std::move(result));
        });
        return requestId;
    }
    void cancel(Async::RequestId requestId)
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
        if (entry && entry->process) entry->process->cancel(requestId);
    }
    static QString serviceReadiness(const Entry &entry, const QString &capability)
    {
        const ExtensionReadiness *effective = nullptr;
        for (const auto &ready : entry.manifest.status.readiness) {
            if (ready.capability != capability) continue;
            if (ready.connection == entry.binding) { effective = &ready; break; }
            if (!ready.connection) effective = &ready;
        }
        if (!effective) return u"unavailable"_s;
        using enum ExtensionReadiness::State;
        switch (effective->state) {
        case Ready: return {};
        case NeedsSignIn: return u"needs_sign_in"_s;
        case Degraded: return effective->reason.isEmpty() ? u"degraded"_s : effective->reason;
        case Unavailable: return effective->reason == u"storage_unavailable"_s ? effective->reason : u"unavailable"_s;
        }
        Q_UNREACHABLE_RETURN(QString());
    }
    QString serviceAdmission(Entry *entry, const ExtensionConnectionRef &connection, const QString &capability)
    {
        if (!entry || !entry->enabled || !entry->manifest.status.granted.contains(capability))
            return u"capability_denied"_s;
        const auto approved = readApproval(settings.setting(approvalKey(entry->manifest.status.id)));
        if (!grantFor(entry->manifest, approved).contains(capability))
            return u"capability_denied"_s;
        if (!backlogsLoaded || !eligible(*entry) || !live(*entry, entry->generation))
            return u"extension_unavailable"_s;
        const auto *row = currentConnection(*entry);
        if (!row || !entry->binding) {
            const auto readiness = serviceReadiness(*entry, capability);
            return readiness.isEmpty() ? u"stale_connection"_s : readiness;
        }
        if (entry->opening || entry->removing || entry->binding != connection
            || row->status.ref != connection || row->fingerprint != approved.fingerprint)
            return u"stale_connection"_s;
        return serviceReadiness(*entry, capability);
    }
    static Async::Result<ExtensionCatalogue::Result> catalogueFailure(Async::RequestId id, QString code)
    {
        const bool stale = code == u"stale_navigation"_s || code == u"stale_connection"_s || code == u"stale_cursor"_s;
        const auto status = stale ? Async::Status::Superseded
            : code == u"canceled"_s ? Async::Status::Canceled : Async::Status::Failed;
        return {id, 0, status, {}, {std::move(code), u"Catalogue request did not complete"_s}};
    }
    void postCatalogueFailure(QPointer<QObject> owner, Async::RequestId id, QString code, ExtensionCatalogue::Reply done)
    {
        if (owner && done) QTimer::singleShot(0, q, [owner, failure = catalogueFailure(id, std::move(code)), done = std::move(done)]() mutable {
            if (owner) done(std::move(failure));
        });
    }
    void abandonCatalogue(QObject *owner, const QString &code, bool cancelWire = true)
    {
        auto it = catalogue.find(owner);
        if (it == catalogue.end()) return;
        auto navigation = std::move(it.value());
        catalogue.erase(it);
        QObject::disconnect(navigation.destroyed);
        abandonNavigationArtwork(owner, code == u"invalid_catalogue_reply"_s ? u"invalid_resource_reply"_s : code, cancelWire);
        if (!navigation.pending) return;
        auto &pending = *navigation.pending;
        const auto *entry = find(navigation.session.extension);
        if (cancelWire && entry && entry->generation == navigation.session.processGeneration && entry->process)
            entry->process->cancel(pending.id);
        postCatalogueFailure(navigation.owner, pending.id, code, std::move(pending.done));
    }
    void invalidateCatalogue(const Entry &entry, const QString &code, bool cancelWire = true)
    {
        for (const auto &route : std::as_const(catalogueRoutes)) {
            if (route->extension != entry.manifest.status.id) continue;
            route->page.reset();
            route->detail.reset();
        }
        for (auto *owner : catalogue.keys())
            if (catalogue.value(owner).session.extension == entry.manifest.status.id)
                abandonCatalogue(owner, code, cancelWire);
    }
    void serviceReadinessChanged(const Entry &entry, const QString &capability)
    {
        if (capability != ExtensionCatalogue::capability && capability != ExtensionArtwork::capability) return;
        const auto code = serviceReadiness(entry, capability);
        if (code.isEmpty()) return;
        if (capability == ExtensionCatalogue::capability) {
            invalidateCatalogue(entry, code);
        } else {
            for (auto it = catalogueRoutes.cbegin(); it != catalogueRoutes.cend(); ++it) {
                auto &route = **it;
                if (route.extension != entry.manifest.status.id || !route.session) continue;
                for (auto *owner : {&route.pageOwner, &route.detailOwner}) {
                    const auto nav = catalogue.find(owner);
                    if (nav != catalogue.end()) nav->artwork.clear();
                }
                emit q->catalogueArtworkUpdated({it.key(), 0, {}, {}});
            }
            for (auto request : artwork.keys()) {
                const auto it = artwork.constFind(request);
                if (it != artwork.cend() && it->session.extension == entry.manifest.status.id) abandonArtwork(request, code);
            }
        }
    }
    void deliverCatalogue(QObject *owner, quint64 generation, Async::RequestId request)
    {
        using namespace ExtensionCatalogue;
        auto it = catalogue.find(owner);
        if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != request) return;
        auto pending = std::move(*it->pending);
        it->pending.reset();
        const auto session = it->session;
        auto *entry = find(session.extension);
        auto reason = serviceAdmission(entry, session.connection, capability);
        if (reason.isEmpty() && (entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint))
            reason = u"stale_connection"_s;
        if (reason.isEmpty() && !pending.wireReply->ok()) {
            reason = pending.wireReply->error.code;
            if (reason == u"unknown_item"_s && !std::holds_alternative<Detail>(pending.query))
                reason = u"invalid_catalogue_reply"_s;
        }
        std::optional<Wire::Decoded> decoded;
        if (reason.isEmpty()) {
            decoded = Wire::decode(*pending.wireReply->value, pending.query);
            if (!decoded) reason = u"invalid_catalogue_reply"_s;
        }
        if (decoded && entry->manifest.status.granted.contains(ExtensionArtwork::capability)) {
            const auto issue = [&](Item &item) {
                if (!item.artwork) return;
                item.artwork->handle = QUuid::createUuid();
                it->artwork.append(*item.artwork);
            };
            if (auto *page = std::get_if<Page>(&decoded->content)) for (auto &item : page->items) issue(item);
            else issue(std::get<Item>(decoded->content));
        }
        if (!decoded || (decoded->next.isEmpty() && it->artwork.isEmpty())) {
            QObject::disconnect(it->destroyed);
            catalogue.erase(it);
        } else if (!decoded->next.isEmpty()) {
            it->cursor = QUuid::createUuid();
            it->wireCursor = std::move(decoded->next);
            std::get<Page>(decoded->content).next = it->cursor;
        }
        if (!pending.done) return;
        if (!reason.isEmpty()) pending.done(catalogueFailure(request, std::move(reason)));
        else pending.done({request, 0, Async::Status::Ok, Result{
            session, std::move(decoded->content), decoded->retainedBytes, std::move(decoded->presentation)}, {}});
    }
    Async::RequestId requestCatalogue(QObject &owner, const QString &id, const ExtensionConnectionRef &connection,
                                      ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
    {
        using namespace ExtensionCatalogue;
        Q_ASSERT(owner.thread() == q->thread());
        const auto requestId = ++nextRequest;
        const auto reject = [&](QString code) {
            postCatalogueFailure(&owner, requestId, std::move(code), std::move(done));
            return requestId;
        };
        const auto cursor = std::visit([](const auto &input) -> Cursor {
            if constexpr (requires { input.cursor; }) return input.cursor;
            return {};
        }, query);
        if (cursor.isNull()) abandonCatalogue(&owner, u"stale_navigation"_s);
        auto wire = Wire::encode(query, connection);
        if (!wire) return reject(u"invalid_catalogue_request"_s);
        auto *entry = find(id);
        if (const auto reason = serviceAdmission(entry, connection, capability); !reason.isEmpty()) return reject(reason);
        const Session session{id, entry->approval.fingerprint, entry->generation, connection};
        auto current = catalogue.find(&owner);
        if (!cursor.isNull() && (current == catalogue.end() || current->cursor != cursor
                || current->session != session || current->method != wire->method || current->params != wire->params))
            return reject(u"stale_cursor"_s);
        if (std::ranges::count_if(catalogue, [](const auto &nav) { return nav.pending.has_value(); }) >= Wire::maxPending
            || (current == catalogue.end() && catalogue.size() >= Wire::maxNavigations))
            return reject(u"extension_busy"_s);
        if (current == catalogue.end()) {
            auto destroyed = QObject::connect(&owner, &QObject::destroyed, q, [this, key = &owner] {
                abandonCatalogue(key, u"canceled"_s);
            });
            current = catalogue.insert(&owner, {session, ++nextNavigation, &owner, destroyed, wire->method, wire->params, {}, {}, {}, {}});
        } else {
            const auto generation = current->generation;
            wire->params.insert(u"cursor"_s, std::exchange(current->wireCursor, {}));
            current->cursor = {};
            current->artwork.clear();
            abandonNavigationArtwork(&owner, u"stale_navigation"_s);
            current = catalogue.find(&owner);
            if (current == catalogue.end() || current->generation != generation) return reject(u"stale_navigation"_s);
        }
        current->pending.emplace(CataloguePending{requestId, std::move(query), std::move(done), {}});
        entry->idleSince = now();
        entry->process->request(requestId, std::move(wire->method), std::move(wire->params), Wire::deadlineMs,
            [this, key = &owner, generation = current->generation, requestId](auto reply) {
                auto it = catalogue.find(key);
                if (it == catalogue.end() || it->generation != generation || !it->pending || it->pending->id != requestId) return;
                it->pending->wireReply.emplace(std::move(reply));
                QTimer::singleShot(0, q, [this, key, generation, requestId] { deliverCatalogue(key, generation, requestId); });
            });
        return requestId;
    }
    void closeCatalogueRoute(const QUuid &key)
    {
        const auto route = catalogueRoutes.take(key);
        if (!route) return;
        abandonCatalogue(&route->pageOwner, u"canceled"_s);
        abandonCatalogue(&route->detailOwner, u"canceled"_s);
    }
    void failCatalogueRoute(const QUuid &key, quint64 serial, const QString &code)
    {
        closeCatalogueRoute(key);
        emit q->catalogueUpdated({key, serial, catalogueFailure(0, code)});
    }
    static std::optional<QString> catalogueReadiness(const Entry &entry)
    {
        // A helper-wide failure can be shown while waiting for scoped readiness.
        const bool reported = std::ranges::any_of(entry.manifest.status.readiness, [&](const auto &ready) {
            return ready.capability == ExtensionCatalogue::capability
                && (ready.connection ? ready.connection == entry.binding
                                     : ready.state != ExtensionReadiness::State::Ready);
        });
        if (!reported) return {};
        return serviceReadiness(entry, ExtensionCatalogue::capability);
    }
    void advanceCatalogueRoute(const QUuid &key)
    {
        using namespace ExtensionCatalogue;
        const auto route = catalogueRoutes.value(key);
        if (!route) return;
        const auto fail = [&](const QString &code) { failCatalogueRoute(key, route->openingSerial, code); };
        auto *entry = find(route->extension);
        if (!entry || !entry->enabled || entry->approval.fingerprint != route->fingerprint
            || !entry->manifest.status.granted.contains(capability)
            || !grantFor(entry->manifest, readApproval(settings.setting(approvalKey(route->extension)))).contains(capability))
            return fail(u"capability_denied"_s);
        if (route->session && (!live(*entry, route->session->processGeneration)
                || entry->binding != route->session->connection || entry->opening))
            return fail(u"stale_connection"_s);
        if (!eligible(*entry) || !entry->manifest.status.granted.contains(u"connections"_s))
            return fail(u"extension_unavailable"_s);
        if (!backlogsLoaded) {
            if (!error.isEmpty()) fail(u"extension_unavailable"_s);
            return;
        }
        const auto *row = currentConnection(*entry);
        if (!row || row->fingerprint != route->fingerprint) {
            return fail(route->account.isEmpty() ? u"needs_sign_in"_s : u"stale_connection"_s);
        }
        if (route->account.isEmpty()) route->account = row->status.ref.id;
        if (row->status.ref.id != route->account || entry->removing) return fail(u"stale_connection"_s);
        if (!route->processGeneration) {
            if (entry->process && entry->process->running() && entry->process->stopping()) return;
            if (!start(*entry, row->status.ref)) return fail(u"extension_unavailable"_s);
            route->processGeneration = entry->generation;
        }
        if (entry->generation != *route->processGeneration || !entry->process || !entry->process->running())
            return fail(u"extension_unavailable"_s);
        if (entry->reopenRejected) return fail(u"stale_connection"_s);
        if (!entry->process->ready() || entry->opening) return;
        const auto readiness = catalogueReadiness(*entry);
        if (!readiness) {
            if (!route->openingSerial) fail(u"extension_unavailable"_s);
            return;
        }
        if (!readiness->isEmpty()) return fail(*readiness);
        if (entry->binding != row->status.ref) return;
        if (route->openingSerial) {
            route->session = Session{route->extension, route->fingerprint, entry->generation, *entry->binding};
            route->deadline.stop();
            const auto serial = std::exchange(route->openingSerial, 0);
            sendCatalogueRoute(key, *route, serial, Browse{route->destination, {}});
        }
    }
    void openCatalogueRoute(const QUuid &key, quint64 serial, QString extension, QString destination)
    {
        using namespace ExtensionCatalogue;
        closeCatalogueRoute(key);
        const auto *entry = find(extension);
        if (!entry || catalogueRoutes.size() >= Wire::maxNavigations
            || !std::ranges::any_of(entry->manifest.status.destinations, [&](const auto &candidate) {
                return candidate.id == destination;
            })) return failCatalogueRoute(key, serial, u"capability_denied"_s);
        auto route = std::make_shared<CatalogueRoute>();
        route->extension = std::move(extension);
        route->destination = std::move(destination);
        route->fingerprint = entry->manifest.fingerprint;
        route->openingSerial = serial;
        route->deadline.setSingleShot(true);
        QObject::connect(&route->deadline, &QTimer::timeout, q, [this, key, serial] {
            const auto current = catalogueRoutes.value(key);
            if (current && current->openingSerial == serial) failCatalogueRoute(key, serial, u"extension_unavailable"_s);
        }, Qt::QueuedConnection);
        route->deadline.start(Wire::deadlineMs);
        catalogueRoutes.insert(key, std::move(route));
        advanceCatalogueRoute(key);
    }
    void queryCatalogueRoute(const QUuid &key, quint64 serial, ExtensionCatalogue::Query query)
    {
        const auto route = catalogueRoutes.value(key);
        if (!route || !route->session) {
            emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"extension_unavailable"_s)});
            return;
        }
        advanceCatalogueRoute(key);
        if (catalogueRoutes.contains(key)) sendCatalogueRoute(key, *route, serial, std::move(query));
    }
    void sendCatalogueRoute(const QUuid &key, CatalogueRoute &route, quint64 serial, ExtensionCatalogue::Query query)
    {
        using namespace ExtensionCatalogue;
        const bool detail = std::holds_alternative<Detail>(query);
        if (!detail) closeCatalogueDetail(route);
        (detail ? route.detailSerial : route.pageSerial) = serial;
        (detail ? route.detail : route.page).reset();
        if (const auto *browse = std::get_if<Browse>(&query); browse && browse->destination != route.destination) {
            abandonCatalogue(&route.pageOwner, u"stale_navigation"_s);
            emit q->catalogueUpdated({key, serial, catalogueFailure(0, u"invalid_catalogue_request"_s)});
            return;
        }
        requestCatalogue(detail ? route.detailOwner : route.pageOwner, route.extension,
                         route.session->connection, std::move(query), [this, key, serial, detail](auto reply) {
            const auto active = catalogueRoutes.value(key);
            if (active && reply.ok() && active->session == reply.value->session
                && (detail ? active->detailSerial : active->pageSerial) == serial) {
                // Page rows share the checked reply's Qt storage.
                (detail ? active->detail : active->page).emplace(reply.request, reply.value->content, reply.value->presentation);
            }
            emit q->catalogueUpdated({key, serial, std::move(reply)});
        });
    }
    void closeCatalogueDetail(CatalogueRoute &route)
    {
        route.detailSerial = 0;
        route.detail.reset();
        abandonCatalogue(&route.detailOwner, u"canceled"_s);
    }
    std::expected<const ExtensionCatalogue::Item *, ExtensionCatalogue::ObservationError>
    selectedCatalogueItem(const CatalogueRoute &route, const ExtensionCatalogue::ObservationSelection &selection)
    {
        using namespace ExtensionCatalogue;
        const bool detail = !selection.row;
        const auto &checked = detail ? route.detail : route.page;
        if (!route.session || !selection.serial || (detail ? route.detailSerial : route.pageSerial) != selection.serial
            || !checked || checked->request != selection.request)
            return std::unexpected(ObservationError{ObservationError::StaleSelection});
        const auto &session = *route.session;
        auto *entry = find(session.extension);
        if (!serviceAdmission(entry, session.connection, capability).isEmpty()
            || entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
            return std::unexpected(ObservationError{ObservationError::StaleSelection});

        const auto *item = std::get_if<Item>(&checked->content);
        if (const auto *page = std::get_if<Page>(&checked->content); page && selection.row
            && *selection.row >= 0 && *selection.row < page->items.size())
            item = &page->items.at(*selection.row);
        if (!item || item->source.ref != selection.expected.ref || item->kind != selection.expected.kind)
            return std::unexpected(ObservationError{ObservationError::SubjectMismatch});
        return item;
    }
    const ExtensionCatalogue::Artwork *routeArtwork(CatalogueRoute &route, const ExtensionArtwork::RouteRequest &request)
    {
        if (!route.session || !request.serial || (request.detail ? route.detailSerial : route.pageSerial) != request.serial)
            return nullptr;
        auto *entry = find(route.extension);
        const auto &session = *route.session;
        if (!serviceAdmission(entry, session.connection, ExtensionCatalogue::capability).isEmpty()
            || !serviceAdmission(entry, session.connection, ExtensionArtwork::capability).isEmpty()
            || entry->generation != session.processGeneration || entry->approval.fingerprint != session.fingerprint)
            return nullptr;
        const auto nav = catalogue.constFind(request.detail ? &route.detailOwner : &route.pageOwner);
        if (nav == catalogue.cend() || nav->session != session || request.handle.isNull()) return nullptr;
        const auto found = std::ranges::find(nav->artwork, request.handle, &ExtensionCatalogue::Artwork::handle);
        return found == nav->artwork.end() ? nullptr : &*found;
    }
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
    {
        using namespace ExtensionArtwork;
        if (!request.token) return;
        const int side = static_cast<int>(request.size);
        if (request.size != Size::Row && request.size != Size::Header && request.size != Size::Detail) {
            emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        const auto route = catalogueRoutes.value(request.route);
        const auto *descriptor = route ? routeArtwork(*route, request) : nullptr;
        if (!descriptor) {
            emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
            return;
        }
        const auto key = cacheKey(*route->session, *descriptor, request.size);
        if (key && request.cached && request.cached->key == *key && request.cached->rgba.size() == side * side * 4) {
            emit q->catalogueArtworkUpdated({request.route, request.token, std::move(request.cached->rgba), {}});
            return;
        }
        request.cached.reset();
        auto &owner = request.detail ? route->detailOwner : route->pageOwner;
        const auto size = request.size;
        requestArtwork(owner, *route->session, *descriptor, [this, request = std::move(request), key](auto reply) {
            const auto current = catalogueRoutes.value(request.route);
            if (!reply.ok() || !current || !routeArtwork(*current, request)) {
                emit q->catalogueArtworkUpdated({request.route, request.token, {}, {}});
                return;
            }
            emit q->catalogueArtworkUpdated({request.route, request.token, std::move(reply.value->image.rendition), key});
        }, size);
    }
    static void postArtworkFailure(ExtensionHost *host, QPointer<QObject> owner, Async::RequestId request,
                                   QString code, ExtensionArtwork::Reply done)
    {
        if (!owner || !done) return;
        const auto status = code == u"canceled"_s ? Async::Status::Canceled
            : (code == u"stale_connection"_s || code == u"stale_navigation"_s)
                ? Async::Status::Superseded : Async::Status::Failed;
        QTimer::singleShot(0, host, [owner, request, status, code = std::move(code), done = std::move(done)]() mutable {
            if (owner) done({request, 0, status, {}, {std::move(code), u"Artwork request did not complete"_s}});
        });
    }
    void abandonArtwork(Async::RequestId request, const QString &code, bool cancelWire = true)
    {
        auto it = artwork.find(request);
        if (it == artwork.end() || !it->done || it->permit->canceled) return;
        it->permit->canceled = true;
        it->timer->stop();
        it->timer->deleteLater();
        const auto *entry = find(it->session.extension);
        const bool sameProcess = entry && entry->generation == it->session.processGeneration;
        if (it->worker && it->rendition) it->cancellation = code;
        else finishArtworkFailure(it, code);
        if (cancelWire && sameProcess && entry->process) entry->process->cancel(request);
    }
    void finishArtworkFailure(QHash<Async::RequestId, ArtworkPending>::iterator it, QString code)
    {
        const auto request = it.key();
        auto done = std::move(it->done);
        const auto owner = it->rendition ? QPointer<QObject>(q) : it->owner;
        if (!it->worker) artwork.erase(it);
        postArtworkFailure(q, owner, request, std::move(code), std::move(done));
    }
    void abandonNavigationArtwork(QObject *owner, const QString &code, bool cancelWire = true)
    {
        for (auto request : artwork.keys()) {
            const auto it = artwork.constFind(request);
            if (it != artwork.cend() && it->key == owner) abandonArtwork(request, code, cancelWire);
        }
    }
    QString artworkAdmission(const ArtworkPending &pending)
    {
        const auto current = catalogue.constFind(pending.key);
        if (!pending.owner || current == catalogue.cend() || current->generation != pending.navigation)
            return u"stale_navigation"_s;
        if (pending.permit->deadline.hasExpired()) return u"timeout"_s;
        auto *entry = find(pending.session.extension);
        const auto code = serviceAdmission(entry, pending.session.connection, ExtensionArtwork::capability);
        if (!code.isEmpty()) return code;
        if (entry->generation != pending.session.processGeneration || entry->approval.fingerprint != pending.session.fingerprint)
            return u"stale_connection"_s;
        return {};
    }
    template<class Work, class Done>
    void runArtworkWorker(Async::RequestId request, ArtworkPending &pending, Work work, Done done)
    {
        using Output = std::invoke_result_t<Work>;
        pending.worker = true;
        auto *watch = new QFutureWatcher<Output>(q);
        QObject::connect(watch, &QFutureWatcher<Output>::finished, q, [this, request, watch, done = std::move(done)] {
            watch->deleteLater();
            auto result = watch->future().takeResult();
            auto it = artwork.find(request);
            it->worker = false;
            if (!it->done || !it->cancellation.isEmpty()) {
                if (it->done) finishArtworkFailure(it, it->cancellation);
                else artwork.erase(it);
                if (shuttingDown) checkShutdown();
                return;
            }
            auto code = artworkAdmission(*it);
            if (!code.isEmpty()) abandonArtwork(request, code);
            else done(request, *it, std::move(result));
        });
        watch->setFuture(QtConcurrent::run(&artworkWorker, std::move(work)));
    }
    void artworkWireRequest(Async::RequestId request, const ArtworkPending &pending, const QString &method,
                            QJsonObject params, bool consuming)
    {
        auto *entry = find(pending.session.extension);
        entry->process->request(request, method, std::move(params), static_cast<int>(pending.permit->deadline.remainingTime()),
            [this, request, consuming](auto reply) {
                QTimer::singleShot(0, q, [this, request, consuming, reply = std::move(reply)]() mutable {
                    artworkWireReply(request, consuming, std::move(reply));
                });
            });
    }
    void artworkWireReply(Async::RequestId request, bool consuming, Async::Result<QJsonObject> reply)
    {
        auto it = artwork.find(request);
        if (it == artwork.end() || !it->done || it->permit->canceled) return;
        auto &pending = *it;
        auto code = artworkAdmission(pending);
        if (code.isEmpty() && !reply.ok()) code = reply.error.code;
        if (!code.isEmpty()) {
            abandonArtwork(request, code);
            return;
        }
        if (consuming) {
            if (reply.value->value(u"released"_s) != QJsonValue(true)
                || reply.value->value(u"ticket"_s).toString() != pending.ticket) {
                abandonArtwork(request, u"invalid_consumption_reply"_s);
                return;
            }
            pending.timer->stop();
            pending.timer->deleteLater();
            auto delivered = std::move(pending);
            artwork.erase(it);
            delivered.done({request, 0, Async::Status::Ok,
                ExtensionArtwork::Result{std::move(delivered.session), delivered.descriptor.handle, std::move(delivered.image)}, {}});
            return;
        }
        auto file = ExtensionArtwork::stagedFile(*reply.value, pending.ticket, code);
        if (!file) {
            abandonArtwork(request, code);
            return;
        }
        runArtworkWorker(request, pending,
            [root = std::move(pending.root), file = std::move(*file), descriptor = pending.descriptor,
             permit = pending.permit, rendition = pending.rendition] {
                return ExtensionArtwork::verify(*root, file, descriptor, *permit, rendition);
            }, [this](auto id, auto &job, ExtensionArtwork::CheckedImage checked) {
                if (!checked.error.isEmpty()) {
                    abandonArtwork(id, checked.error);
                    return;
                }
                job.image = std::move(checked.image);
                auto params = job.session.connection.toJson();
                params.insert(u"ticket"_s, job.ticket);
                artworkWireRequest(id, job, u"resource.consumed"_s, std::move(params), true);
            });
    }
    Async::RequestId requestArtwork(QObject &owner, const ExtensionCatalogue::Session &session,
                                    const ExtensionCatalogue::Artwork &descriptor, ExtensionArtwork::Reply done,
                                    std::optional<ExtensionArtwork::Size> rendition = {})
    {
        Q_ASSERT(owner.thread() == q->thread());
        const auto request = ++nextRequest;
        const auto reject = [&](QString code) {
            postArtworkFailure(q, rendition ? q : &owner, request, std::move(code), std::move(done));
            return request;
        };
        if (!done) return request;
        auto *entry = find(session.extension);
        const auto code = serviceAdmission(entry, session.connection, ExtensionArtwork::capability);
        if (!code.isEmpty()) return reject(code);
        const auto current = catalogue.constFind(&owner);
        if (current == catalogue.cend() || current->session != session || descriptor.handle.isNull()
            || !current->artwork.contains(descriptor))
            return reject(u"stale_navigation"_s);
        if (artwork.size() >= ExtensionArtwork::maxPending) return reject(u"resource_busy"_s);
        auto *timer = new QTimer(q);
        timer->setSingleShot(true);
        timer->setTimerType(Qt::PreciseTimer);
        QObject::connect(timer, &QTimer::timeout, q, [this, request] { abandonArtwork(request, u"timeout"_s); });
        auto pending = artwork.insert(request, {&owner, &owner, current->generation, session, descriptor,
            QUuid::createUuid().toString(QUuid::WithoutBraces), std::move(done),
            std::make_shared<ExtensionArtwork::Permit>(), {}, {}, timer, false, rendition, {}});
        timer->start(ExtensionArtwork::deadlineMs);
        entry->idleSince = now();
        runArtworkWorker(request, *pending,
            [path = QDir(paths.cacheRoot).filePath(session.extension), permit = pending->permit] {
                return ExtensionArtwork::pinRoot(path, *permit);
            }, [this](auto id, auto &job, std::shared_ptr<const ExtensionArtwork::Root> root) {
                if (!root) {
                    abandonArtwork(id, u"resource_cache_unavailable"_s);
                    return;
                }
                job.root = std::move(root);
                auto params = job.session.connection.toJson();
                params.insert(u"ticket"_s, job.ticket);
                params.insert(u"ref"_s, job.descriptor.ref);
                artworkWireRequest(id, job, ExtensionArtwork::capability, std::move(params), false);
            });
        return request;
    }
    void deliver(const QString &id)
    {
        auto *entry = find(id);
        if (!initialized || !entry || !eligible(*entry) || !entry->process || !entry->process->ready()
            || entry->fetching || entry->ackWriting || entry->delivered.size() >= 256
            || !entry->manifest.status.granted.contains(QStringLiteral("playback.report"))) return;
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
                    if (current->activeWork == 0) current->activeHoldStarted = false;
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
            if (!ok) { storageFailure(problem); }
            else refresh();
            if (!current || current->generation != generation) return;
            current->ackWriting = false;
            if (!ok) return;
            current->lastAck = seq;
            for (auto it = current->delivered.begin(); it != current->delivered.end();) {
                if (*it <= seq) {
                    current->acknowledgedDelivered.insert(*it);
                    it = current->delivered.erase(it);
                } else ++it;
            }
            while (current->acknowledgedDelivered.size() > 256)
                current->acknowledgedDelivered.erase(std::min_element(current->acknowledgedDelivered.begin(), current->acknowledgedDelivered.end()));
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
            if (status.outboxBacklog > 0 && status.granted.contains(QStringLiteral("playback.report")) && eligible(entry)) { start(entry); deliver(id); }
            if (entry.process && entry.process->ready() && entry.process->idle() && status.outboxBacklog == 0
                && entry.pendingWrites == 0 && entry.delivered.isEmpty()
                && (!entry.signIn || !entry.signIn->active())
                && std::ranges::none_of(artwork, [&](const auto &job) { return job.done && job.session.extension == id; })
                && (entry.activeWork == 0 || entry.activeUntil.hasExpired()) && now() - entry.idleSince >= timing.idleMs)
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
        if (outboxClosed && !running && secrets.idle() && artwork.isEmpty()) { finishShutdown(true); return; }
        if (now() >= shutdownDeadline) {
            emit q->notice(QStringLiteral("Extension shutdown exceeded its budget; retained reports will recover on restart"), 12000);
            finishShutdown(false);
        }
    }
};

ExtensionHost::Paths ExtensionHost::defaultPaths(const AppPaths::Profile &profile)
{
    Paths paths;
    const QString &root = profile.root;
    paths.profileRoot = root;
    paths.configRoot = profile.config;
    paths.dataRoot = QDir(AppPaths::dataDir(profile, true)).filePath(QStringLiteral("extensions-data"));
    paths.stateRoot = QDir(AppPaths::stateDir(profile, true)).filePath(QStringLiteral("extensions"));
    paths.cacheRoot = QDir(AppPaths::cacheDir(profile, true)).filePath(QStringLiteral("extensions"));
    paths.outboxPath = QDir(AppPaths::stateDir(profile, true)).filePath(QStringLiteral("extensions.sqlite"));
    paths.manifestDirs.append(root.isEmpty() ? QDir(AppPaths::dataDir(profile, true)).filePath(QStringLiteral("extensions"))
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
    : ExtensionHost(std::move(paths), settings, Timing{}, parent) {}
ExtensionHost::ExtensionHost(Paths paths, SettingsStore &settings, Timing timing, QObject *parent)
    : QObject(parent), d(std::make_unique<Impl>(this, std::move(paths), settings, timing)) {}
ExtensionHost::~ExtensionHost()
{
    for (const auto &navigation : std::as_const(d->catalogue)) QObject::disconnect(navigation.destroyed);
    for (const auto &job : std::as_const(d->artwork)) job.permit->canceled = true;
    d->secrets.stop();
    for (auto &[id, entry] : d->entries) delete entry.signIn;
}
QVector<ExtensionStatus> ExtensionHost::extensions() const
{
    QVector<ExtensionStatus> statuses;
    const bool hasSignInSlot = d->signInSlotAvailable();
    for (const auto &[id, entry] : d->entries) {
        auto status = entry.manifest.status;
        status.outboxBacklog += entry.pendingWrites;
        status.signInAvailable = hasSignInSlot && d->signInAvailable(entry) && (!entry.signIn || !entry.signIn->active());
        if (extensionCanInvokeActions(status.state) && !status.granted.contains(QStringLiteral("actions"))) status.actions.clear();
        for (const auto &row : entry.connections) {
            auto connection = row.status;
            connection.connected = entry.binding == connection.ref;
            if (connection.connected) connection.work.active = entry.activeWork;
            status.connections.append(std::move(connection));
        }
        statuses.append(std::move(status));
    }
    return statuses;
}
QString ExtensionHost::lastError() const { return d->error; }
ExtensionSecrets &ExtensionHost::nativeSecrets() { return d->secrets; }
ExtensionSecretStatus ExtensionHost::secretStatus() const { return d->secrets.status(); }
bool ExtensionHost::selectSecretBackend(ExtensionSecretBackend backend)
{
    if (d->shuttingDown) return false;
    if (d->secrets.status().backend == backend) return true;
    if (!d->settings.setSetting(secretBackendSetting, extensionSecretBackendName(backend))) return false;
    d->secrets.selectBackend(backend);
    return true;
}
ExtensionSecrets::VaultState ExtensionHost::secretVaultState() const { return d->secrets.vaultState(); }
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
    d->secrets.transfer(id, entry->approval.fingerprint, connection.id, entry->manifest.secretSlots,
        source, destination, removeVaultSource, [permit = entry->secretBinding, cancelPermit] { return *permit && *cancelPermit; }, std::move(reply));
}
bool ExtensionHost::setEnabled(const QString &id, bool enabled, bool acknowledgeBacklog,
                               const QStringList &optionalGrants)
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
        Approval approval{current.fingerprint, current.status.capabilities, true, false};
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
        entry->approval = std::move(approval);
        const auto backlog = entry->manifest.status.outboxBacklog;
        const auto oldest = entry->manifest.status.oldestUnackedMs;
        entry->manifest = std::move(current);
        entry->manifest.status.outboxBacklog = backlog;
        entry->manifest.status.oldestUnackedMs = oldest;
        d->invalidateSignIn(*entry);
        if (entry->process) {
            ++entry->generation;
            entry->process->stop();
            entry->process->deleteLater();
            entry->process = nullptr;
        }
        d->clearBinding(*entry);
        entry->opening.reset();
        entry->allowAfterRemoval = false;
        entry->blocked = false; entry->crashes.clear(); entry->retryAt = 0; entry->wakeFailed = false;
    } else {
        auto approval = entry->approval;
        approval.enabled = false;
        if (!saveApproval(d->settings, id, approval)) {
            d->error = QStringLiteral("Cannot save extension disablement"); return false;
        }
        d->invalidateCatalogue(*entry, u"capability_denied"_s);
        entry->approval = std::move(approval);
        entry->manifest.status.granted.clear();
        entry->manifest.status.readiness.clear();
        d->invalidateSignIn(*entry);
        d->clearBinding(*entry);
    }
    entry->enabled = enabled;
    entry->manifest.status.state = enabled ? ExtensionStatus::State::Stopped : ExtensionStatus::State::Disabled;
    if (!enabled && entry->process) entry->process->stop();
    if (!enabled && (entry->manifest.status.outboxBacklog > 0 || entry->pendingWrites > 0))
        emit notice(QStringLiteral("Extension disabled; pending reports are retained"), 12000);
    emit extensionsChanged();
    d->tick();
    d->scheduleWakes();
    return true;
}
bool ExtensionHost::beginSignIn(const QString &id, const ExtensionConnectionRef &connection, const QString &owner)
{
    auto *entry = d->find(id);
    if (!entry || !d->signInAvailable(*entry) || entry->binding != connection || owner.isEmpty()
        || (entry->signIn && entry->signIn->active())) return false;
    if (!d->signInSlotAvailable()) return false;
    if (entry->signIn) entry->signIn->deleteLater();
    entry->signIn = new ExtensionAuth(*entry->process, connection, entry->manifest.status.name, owner,
        ++d->nextRequest, [this, entry] {
            entry->idleSince = now();
            emit extensionsChanged();
        }, this);
    entry->signIn->begin();
    emit extensionsChanged();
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
Async::RequestId ExtensionHost::requestCatalogue(QObject &owner, const QString &id, const ExtensionConnectionRef &connection,
                                                 ExtensionCatalogue::Query query, ExtensionCatalogue::Reply done)
{
    return d->requestCatalogue(owner, id, connection, std::move(query), std::move(done));
}
Async::RequestId ExtensionHost::requestArtwork(QObject &owner, const ExtensionCatalogue::Session &session,
                                               const ExtensionCatalogue::Artwork &artwork, ExtensionArtwork::Reply done)
{
    return d->requestArtwork(owner, session, artwork, std::move(done));
}
void ExtensionHost::closeCatalogue(QObject &owner) { d->abandonCatalogue(&owner, u"canceled"_s); }
void ExtensionHost::openCatalogueRoute(QUuid route, quint64 serial, QString extension, QString destination)
{
    d->openCatalogueRoute(route, serial, std::move(extension), std::move(destination));
}
void ExtensionHost::queryCatalogueRoute(QUuid route, quint64 serial, ExtensionCatalogue::Query query)
{
    d->queryCatalogueRoute(route, serial, std::move(query));
}
ExtensionCatalogue::PrepareObservation
ExtensionHost::prepareCatalogueObservation(const ExtensionCatalogue::ObservationSelection &selection)
{
    Q_ASSERT(QThread::currentThread() == thread());
    using namespace ExtensionCatalogue;
    using muzaiten::musicdata::RecordKind;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route) return std::unexpected(ObservationError{ObservationError::StaleSelection});
    const auto item = d->selectedCatalogueItem(*route, selection);
    if (!item) return std::unexpected(item.error());
    const auto prepare = [&](RecordKind kind) { return PreparedObservation(*route->session, **item, kind); };
    switch ((*item)->kind) {
    case SubjectKind::Artist: return prepare(RecordKind::Artist);
    case SubjectKind::Work: return prepare(RecordKind::Work);
    case SubjectKind::ReleaseGroup: return prepare(RecordKind::ReleaseGroup);
    case SubjectKind::Release: return prepare(RecordKind::Release);
    case SubjectKind::Recording: return prepare(RecordKind::Recording);
    case SubjectKind::Track: return std::unexpected(ObservationError{ObservationError::MissingTrackOwnership});
    case SubjectKind::Playlist:
    case SubjectKind::Genre:
    case SubjectKind::Link: return std::unexpected(ObservationError{ObservationError::BrowseOnly});
    }
    Q_UNREACHABLE();
}
void ExtensionHost::bindCatalogueOwner(muzaiten::domain::DomainCoordinator &owner)
{
    Q_ASSERT(QThread::currentThread() == thread() && owner.thread() == thread());
    Q_ASSERT(!d->catalogueOwner);
    d->catalogueOwner = &owner;
}
void ExtensionHost::admitCatalogue(ExtensionCatalogue::AdmissionRequest request, ExtensionCatalogue::AdmissionReply reply)
{
    Q_ASSERT(QThread::currentThread() == thread());
    using namespace ExtensionCatalogue;
    using namespace muzaiten::domain;
    if (!d->catalogueOwner || d->shuttingDown) {
        reply(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue admission is unavailable"}));
        return;
    }
    if (request.id.isNull()) {
        reply(std::unexpected(CoreError{CoreErrorCode::Rejected, "Missing catalogue admission ID"}));
        return;
    }
    auto checked = prepareCatalogueObservation(request.selection);
    if (!checked) {
        const auto code = checked.error().code;
        const bool stale = code == ObservationError::StaleSelection || code == ObservationError::SubjectMismatch;
        reply(std::unexpected(CoreError{stale ? CoreErrorCode::StaleRevision : CoreErrorCode::Rejected,
            stale ? "Catalogue selection is stale" : "Catalogue selection cannot be admitted"}));
        return;
    }
    const auto submitted = d->catalogueOwner->submit(this, CoreCommand{
        request.id.toString(QUuid::WithoutBraces).toStdString(),
        AdmitObservation{std::make_shared<PreparedObservation>(std::move(*checked))}, {}}, reply);
    if (!submitted) reply(std::unexpected(submitted.error()));
}
std::optional<ExtensionCatalogue::CheckedAction>
ExtensionHost::checkedCatalogueAction(const ExtensionCatalogue::ActionSelection &selection)
{
    using namespace ExtensionCatalogue;
    using enum Component::Action;
    const auto route = d->catalogueRoutes.value(selection.route);
    if (!route || !route->session || *route->session != selection.session || !selection.serial
        || selection.detail != (route->detailSerial != 0)
        || (selection.detail ? route->detailSerial : route->pageSerial) != selection.serial) return {};
    const auto &checked = selection.detail ? route->detail : route->page;
    auto *entry = d->find(selection.session.extension);
    if (!checked || !d->serviceAdmission(entry, selection.session.connection, capability).isEmpty()
        || entry->generation != selection.session.processGeneration
        || entry->approval.fingerprint != selection.session.fingerprint) return {};

    const auto find = [&](const auto &self, const QVector<Component> &components) -> const Component * {
        for (const auto &component : components) {
            if (component.kind == Component::Kind::Action && component.actionIndex == selection.index) return &component;
            if (const auto *child = self(self, component.children)) return child;
        }
        return nullptr;
    };
    const auto *component = find(find, checked->presentation.components);
    if (!component || component->action == Unavailable || component->action == Search
        || component->action == OpenDestination) return {};
    Item subject;
    if (component->actionRow >= 0) {
        const Item *item = std::get_if<Item>(&checked->content);
        if (const auto *page = std::get_if<Page>(&checked->content); page && component->actionRow < page->items.size())
            item = &page->items.at(component->actionRow);
        if (!item || item->source.ref != selection.subject) return {};
        subject = *item;
    } else if (selection.subject != Reference{}) {
        return {};
    }

    const auto granted = [&](const QString &name) {
        const auto approval = readApproval(d->settings.setting(approvalKey(selection.session.extension)));
        return entry->manifest.status.granted.contains(name) && grantFor(entry->manifest, approval).contains(name);
    };
    std::optional<CatalogueInvocation> invoke;
    if (component->action == Invoke) {
        const auto &actions = entry->manifest.status.actions;
        const auto declared = std::ranges::find(actions, component->target, &ExtensionAction::id);
        if (declared == actions.end() || !declared->catalogue || !granted(u"actions"_s)) return {};
        invoke = declared->catalogue;
    }
    const bool queue = component->action == Enqueue || component->action == PlayNow || component->action == PlayNext
        || (invoke && invoke->outcome != u"message"_s);
    if (queue && (!granted(u"media.resolve"_s) || component->actionRow < 0
        || subject.playable != Playability::Playable || (subject.kind != SubjectKind::Track && subject.kind != SubjectKind::Recording)))
        return {};
    return CheckedAction{*component, std::move(subject), std::move(invoke)};
}

void ExtensionHost::invokeCatalogueAction(ExtensionCatalogue::ActionSelection selection, QJsonObject input,
    ExtensionCatalogue::ActionReply reply)
{
    const auto checked = checkedCatalogueAction(selection);
    if (!checked || !checked->invocation || !ExtensionCatalogue::Wire::validActionInput(*checked->invocation, input))
        return reply({{u"error"_s, u"Catalogue action or input is unavailable."_s}});
    const auto &ref = selection.subject;
    QJsonObject binding{{u"action"_s, checked->component.target},
                        {u"route_serial"_s, static_cast<qint64>(selection.serial)}};
    if (!ref.key.isEmpty())
        binding.insert(u"subject"_s, QJsonObject{{u"service"_s, ref.service}, {u"item"_s, ref.item}, {u"key"_s, ref.key}});
    auto params = selection.session.connection.toJson();
    for (auto it = binding.begin(); it != binding.end(); ++it) params.insert(it.key(), it.value());
    params.insert(u"input"_s, std::move(input));
    params.insert(u"outcome"_s, checked->invocation->outcome);
    d->request(selection.session.extension, u"actions.invoke"_s, params,
        [this, selection, binding, expected = checked->invocation->outcome, reply](Async::Result<QJsonObject> result) {
            if (!checkedCatalogueAction(selection))
                return reply({{u"error"_s, u"Catalogue action is stale or unavailable."_s}});
            if (!result.ok()) return reply({{u"error"_s, u"Catalogue action did not complete."_s}});
            const auto &response = *result.value;
            if (response.value(u"binding"_s).toObject() != binding || response.value(u"kind"_s) != expected)
                return reply({{u"error"_s, u"Extension returned a mismatched catalogue action outcome."_s}});
            if (expected == u"message"_s) {
                const auto message = response.value(u"text"_s);
                if (!message.isString() || message.toString().toUtf8().size() > 1024 || response.size() != 5)
                    return reply({{u"error"_s, u"Extension returned an invalid catalogue action message."_s}});
                return reply({{u"message"_s, plainText(message.toString())}});
            }
            if (response.size() != 4)
                return reply({{u"error"_s, u"Extension returned an invalid catalogue queue outcome."_s}});
            reply({{u"queue"_s, expected}});
        });
}

void ExtensionHost::closeCatalogueDetail(QUuid route)
{
    if (const auto active = d->catalogueRoutes.value(route)) d->closeCatalogueDetail(*active);
}
void ExtensionHost::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    d->requestCatalogueArtwork(std::move(request));
}
void ExtensionHost::closeCatalogueRoute(QUuid route) { d->closeCatalogueRoute(route); }
void ExtensionHost::cancel(Async::RequestId request) { d->cancel(request); }
MediaResolver &ExtensionHost::resolver() { return d->mediaResolver; }
void ExtensionHost::recordSessionEvent(const PlaybackSessionEvent &event)
{
    if (d->shuttingDown) return;
    const auto ref = MediaRef::fromUri(event.trackPath);
    if (!ref) return;
    auto *entry = d->find(ref->extensionId);
    if (!entry || (!entry->manifest.status.capabilities.contains(QStringLiteral("playback.report"))
        && !(entry->approval.fingerprint == entry->manifest.fingerprint
             && entry->approval.capabilities.contains(QStringLiteral("playback.report"))))) return;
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
        if (currentEntry && currentEntry->manifest.status.granted.contains(QStringLiteral("playback.report"))
            && !d->shuttingDown && d->start(*currentEntry)) d->deliver(id);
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
    for (const auto &route : d->catalogueRoutes.keys()) d->failCatalogueRoute(route, 0, u"extension_unavailable"_s);
    d->secrets.stop();
    d->maintenance.stop();
    d->wakeTimer.stop();
    if (done) d->shutdownDone.push_back(std::move(done));
    d->shutdownDeadline = now() + std::max<qint64>(0, budget.count());
    for (auto &[id, entry] : d->entries) {
        d->invalidateCatalogue(entry, u"canceled"_s);
        d->invalidateSignIn(entry);
        if (entry.process) entry.process->stop();
    }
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
                {QStringLiteral("secret_storage"), secretStatus().toJson()},
                {QStringLiteral("storage_ready"), d->initialized && d->backlogsLoaded}, {QStringLiteral("storage_error"), d->error}};
    }
    const QString id = args.value(QStringLiteral("id")).toString();
    if (command == QStringLiteral("extensions-enable") || command == QStringLiteral("extensions-disable")) {
        const bool enable = command == QStringLiteral("extensions-enable");
        QStringList grants;
        if (args.contains(QStringLiteral("grants"))) {
            const auto value = args.value(QStringLiteral("grants"));
            if (!enable || !value.isArray() || value.toArray().size() > 64)
                return failure(QStringLiteral("Extension grants must be a list of optional capabilities"));
            for (const auto &grant : value.toArray()) {
                if (!grant.isString() || grant.toString().isEmpty())
                    return failure(QStringLiteral("Invalid optional extension capability"));
                grants.append(grant.toString());
            }
        }
        if (!setEnabled(id, enable, args.value(QStringLiteral("acknowledge_backlog")).toBool(), grants))
            return failure(lastError());
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-connect")) {
        auto *entry = d->find(id);
        if (!entry || !d->backlogsLoaded || entry->removing || !entry->manifest.status.granted.contains(QStringLiteral("connections")))
            return failure(QStringLiteral("Extension connections are unavailable or need approval"));
        if (!d->eligible(*entry)) return failure(QStringLiteral("Extension is unavailable or needs approval"));
        if (entry->process && entry->process->ready()
            && (entry->reopenRejected || (!entry->binding && !Impl::currentConnection(*entry)))) {
            // A helper that was refused after removal gets a new handshake.
            ++entry->generation;
            entry->process->stop();
            entry->process->deleteLater();
            entry->process = nullptr;
            entry->opening.reset();
        }
        entry->allowAfterRemoval = true;
        entry->reopenOnly.reset();
        entry->reopenRejected = false;
        if (!d->start(*entry)) { entry->allowAfterRemoval = false; return failure(QStringLiteral("Extension could not start")); }
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-remove-connection")) {
        auto *entry = d->find(id);
        const auto ref = ExtensionConnectionRef::read(args);
        if (!entry || !ref || !d->removeConnection(*entry, *ref))
            return failure(QStringLiteral("Extension connection is stale or unavailable"));
        return {{QStringLiteral("ok"), true}, {QStringLiteral("accepted"), true}};
    }
    if (command == QStringLiteral("extensions-invoke")) {
        const auto *entry = d->find(id);
        const QString action = args.value(QStringLiteral("action")).toString();
        if (!entry || !entry->enabled || entry->blocked || !entry->manifest.status.granted.contains(QStringLiteral("actions"))) return failure(QStringLiteral("Extension is disabled or unavailable"));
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
