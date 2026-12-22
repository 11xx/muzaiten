// Include GLib before Qt's keyword macros.
#define SECRET_API_SUBJECT_TO_CHANGE
#include <libsecret/secret.h>

#include "core/QtEventLoopBridge.h"
#include "core/SecretRedactor.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSecretVault.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/ThreadPool.h"
#include <QHash>
#include <QQueue>
#include <QSet>
#include <sodium.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>

namespace {
using Operation = ExtensionSecrets::Operation;
using Result = ExtensionSecrets::Result;
using Backend = ExtensionSecretBackend;
using Value = ExtensionSecrets::Value;
QByteArrayView view(const Value &value) { return value ? QByteArrayView(value->bytes) : QByteArrayView(); }
Value owned(QByteArray bytes) { return std::make_shared<ExtensionSecrets::Sensitive>(std::move(bytes)); }
Value ownedView(QByteArrayView bytes) { return std::make_shared<ExtensionSecrets::Sensitive>(bytes); }
constexpr char service[] = "org.freedesktop.secrets";
constexpr char servicePath[] = "/org/freedesktop/secrets";
constexpr char serviceInterface[] = "org.freedesktop.Secret.Service";
constexpr char itemInterface[] = "org.freedesktop.Secret.Item";
constexpr char collectionInterface[] = "org.freedesktop.Secret.Collection";
constexpr char slotAttribute[] = "org.11xx.muzaiten.slot";
constexpr int maxPending = 32;
constexpr int maxMemorySlots = 256;
constexpr int maxUncertainSlots = 256;

struct Task {
    QByteArray key;
    Value value;
    Operation operation;
    muzaiten::native::Deadline deadline;
    ExtensionSecrets::Active active;
    ExtensionSecrets::Reply reply;
    QByteArray *pinnedKeyring = nullptr;
    bool persistentDestination = false;
    std::optional<Backend> hostBackend = {};
    bool verify = false;
    bool probeDestination = false;
    bool retiredCleanup = false;
    bool current() const { return !deadline.hasExpired() && active(); }
};

struct Answer {
    Result result = Result::Unavailable;
    Value value;
    bool uncertain = false;
};

// Only the single active keyring worker accesses these slots.
struct KeyringOrder {
    QByteArray owner;
    QSet<QByteArray> uncertainSlots;
};

Result dbusFailure(const GError *error)
{
    if (!error) return Result::Unavailable;
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) return Result::Cancelled;
    if (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_ACCESS_DENIED)
        || g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_AUTH_FAILED)
        || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
        return Result::Denied;
    if (g_error_matches(error, SECRET_ERROR, SECRET_ERROR_IS_LOCKED)) return Result::Locked;
    if (g_error_matches(error, SECRET_ERROR, SECRET_ERROR_NO_SUCH_OBJECT)) return Result::Missing;
    g_autofree gchar *remote = g_dbus_error_get_remote_error(error);
    if (g_strcmp0(remote, "org.freedesktop.DBus.Error.InteractiveAuthorizationRequired") == 0)
        return Result::Denied;
    if (g_strcmp0(remote, "org.freedesktop.Secret.Error.IsLocked") == 0) return Result::Locked;
    if (g_strcmp0(remote, "org.freedesktop.Secret.Error.NoSuchObject") == 0) return Result::Missing;
    return Result::Unavailable;
}

class KeyringCall {
public:
    KeyringCall(const Task &request, GCancellable *cancellable, GCancellable *shutdownCancellable, KeyringOrder &ordering)
        : task(request), cancel(cancellable), shutdownCancel(shutdownCancellable), order(ordering) {}
    Answer run()
    {
        if (!task.current()) return {Result::Cancelled, {}, {}};
        if (task.operation == Operation::DeleteIfEqual) return {Result::Unsupported, {}, false};
        g_autoptr(GError) error = nullptr;
        g_autoptr(GDBusConnection) sessionBus = g_bus_get_sync(G_BUS_TYPE_SESSION, cancel, &error);
        if (!sessionBus) return {dbusFailure(error), {}, {}};
        g_dbus_connection_set_exit_on_close(sessionBus, FALSE);
        bus = sessionBus;
        destination = "org.freedesktop.DBus";
        g_autoptr(GVariant) ownerReply = call("/org/freedesktop/DBus", "org.freedesktop.DBus", "GetNameOwner",
                                              g_variant_new("(s)", service), "(s)");
        if (!ownerReply) return answer;
        const char *owner = nullptr;
        g_variant_get(ownerReply, "(&s)", &owner);
        if (!g_dbus_is_unique_name(owner)) return answer;
        const auto ownerIdentity = QByteArray(g_dbus_connection_get_guid(bus)) + '/' + owner;
        if (order.owner != ownerIdentity) {
            order.owner = ownerIdentity;
            order.uncertainSlots.clear();
        }
        if (task.pinnedKeyring) {
            auto &pinned = *task.pinnedKeyring;
            if (!pinned.isEmpty() && pinned != ownerIdentity) return answer;
            pinned = ownerIdentity;
        }
        if (order.uncertainSlots.contains(task.key)) return answer;
        if (task.operation != Operation::Get && order.uncertainSlots.size() >= maxUncertainSlots)
            return {Result::Busy, {}, false};
        destination = owner;

        g_autoptr(GVariant) matches = call(servicePath, serviceInterface, "SearchItems",
                                            g_variant_new("(@a{ss})", attributes()), "(aoao)");
        if (!matches) return answer;
        g_autoptr(GVariant) unlocked = g_variant_get_child_value(matches, 0);
        g_autoptr(GVariant) locked = g_variant_get_child_value(matches, 1);
        const auto unlockedCount = g_variant_n_children(unlocked);
        const auto lockedCount = g_variant_n_children(locked);
        if (task.retiredCleanup && unlockedCount) {
            for (gsize index = 0; index < unlockedCount; ++index) {
                const char *path = nullptr;
                g_variant_get_child(unlocked, index, "&o", &path);
                auto removed = remove(path);
                if (removed.result != Result::Ok && removed.result != Result::Missing) return removed;
            }
            return {lockedCount ? Result::Locked : Result::Ok, {}, false};
        }
        if (unlockedCount + lockedCount > 1) return answer;
        if (lockedCount) return {Result::Locked, {}, {}};
        const char *item = nullptr;
        if (unlockedCount) g_variant_get_child(unlocked, 0, "&o", &item);
        if (item && task.operation == Operation::Delete) return remove(item);
        if (item && task.operation == Operation::PutIfMissing) return {Result::Conflict, {}, false};

        // A search with no match must still distinguish a locked or inaccessible default collection,
        // and destination probes must check the default collection even when an existing item matches.
        const char *collection = nullptr;
        g_autoptr(GVariant) alias = nullptr;
        if (!item || task.probeDestination) {
            alias = call(servicePath, serviceInterface, "ReadAlias", g_variant_new("(s)", "default"), "(o)");
            if (!alias) return answer;
            g_variant_get(alias, "(&o)", &collection);
            if (g_str_equal(collection, "/")) return answer;
            g_autoptr(GVariant) property = call(collection, "org.freedesktop.DBus.Properties", "Get",
                                                 g_variant_new("(ss)", collectionInterface, "Locked"), "(v)");
            if (!property) return answer;
            g_autoptr(GVariant) boxed = g_variant_get_child_value(property, 0);
            g_autoptr(GVariant) value = g_variant_get_variant(boxed);
            if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) return answer;
            if (g_variant_get_boolean(value)) return {Result::Locked, {}, {}};
        }
        if (!task.current()) return {Result::Cancelled, {}, {}};
        if (task.persistentDestination) {
            g_autoptr(GVariant) sessionAlias = call(servicePath, serviceInterface, "ReadAlias",
                g_variant_new("(s)", SECRET_COLLECTION_SESSION), "(o)");
            if (!sessionAlias) return answer;
            const char *session = nullptr;
            g_variant_get(sessionAlias, "(&o)", &session);
            if (!g_str_equal(session, "/")) {
                const bool itemVolatile = item && QByteArray(item).startsWith(QByteArray(session) + '/');
                const bool defaultVolatile = collection && g_str_equal(collection, session);
                if (itemVolatile || defaultVolatile)
                    return {Result::VolatileDestination, {}, false};
            }
        }
        if (task.probeDestination)
            return {item ? Result::Ok : Result::Missing, {}, {}};
        if (!item && task.operation != Operation::Put && task.operation != Operation::PutIfMissing)
            return {Result::Missing, {}, {}};

        // Libsecret negotiates and encodes the encrypted session. Wire calls pin its owner
        // and leave prompt objects unopened.
        g_autoptr(SecretService) proxy = secret_service_open_sync(SECRET_TYPE_SERVICE, owner, SECRET_SERVICE_NONE,
                                                                 cancel, &error);
        if (!proxy) return {dbusFailure(error), {}, {}};
        g_dbus_proxy_set_default_timeout(G_DBUS_PROXY(proxy), remaining());
        if (!secret_service_ensure_session_sync(proxy, cancel, &error))
            return {dbusFailure(error), {}, {}};
        const auto *path = secret_service_get_session_dbus_path(proxy);
        if (path && g_strcmp0(secret_service_get_session_algorithms(proxy), "dh-ietf1024-sha256-aes128-cbc-pkcs7") == 0) {
            if (task.operation == Operation::Get) read(proxy, item, path);
            else put(proxy, item, collection);
        }
        if (path) finishObject(path, "org.freedesktop.Secret.Session", "Close");
        return answer;
    }

private:
    int remaining() const { return static_cast<int>(qMax<qint64>(1, task.deadline.remainingTimeMs())); }

    GVariant *attributes() const
    {
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a{ss}"));
        g_variant_builder_add(&builder, "{ss}", slotAttribute, task.key.constData());
        return g_variant_builder_end(&builder);
    }

    GVariant *call(const char *path, const char *interface, const char *method,
                   GVariant *args, const char *type, bool mutation = false)
    {
        g_autoptr(GVariant) params = args ? g_variant_take_ref(args) : nullptr;
        answer.result = Result::Unavailable;
        if (!task.current()) {
            answer.result = Result::Cancelled;
            return nullptr;
        }
        g_autoptr(GError) error = nullptr;
        auto *reply = g_dbus_connection_call_sync(bus, destination, path, interface, method, params,
                                                  G_VARIANT_TYPE(type), G_DBUS_CALL_FLAGS_NO_AUTO_START,
                                                  remaining(), mutation ? shutdownCancel : cancel, &error);
        if (!reply) {
            answer.result = dbusFailure(error);
            // Only an item operation can authoritatively report a missing slot.
            if (answer.result == Result::Missing && interface != itemInterface) answer.result = Result::Unavailable;
            // A lost acknowledgement gives no ordering guarantee for another mutation.
            if (mutation && (!g_dbus_error_is_remote_error(error)
                || g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY))) {
                order.uncertainSlots.insert(task.key);
                answer.uncertain = true;
            }
        }
        return reply;
    }

    void finishObject(const char *path, const char *interface, const char *method) const
    {
        if (task.deadline.hasExpired()) return;
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, destination, path, interface, method, nullptr,
            G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NO_AUTO_START, qMin(remaining(), 200), cancel, nullptr);
    }

    Answer remove(const char *item)
    {
        g_autoptr(GVariant) reply = call(item, itemInterface, "Delete", nullptr, "(o)", true);
        if (reply) {
            const char *prompt = nullptr;
            g_variant_get(reply, "(&o)", &prompt);
            if (g_str_equal(prompt, "/")) answer.result = Result::Ok;
            else {
                finishObject(prompt, "org.freedesktop.Secret.Prompt", "Dismiss");
                answer.result = Result::Denied;
            }
        }
        return answer;
    }

    void read(SecretService *proxy, const char *item, const char *path)
    {
        g_autoptr(GVariant) reply = call(item, itemInterface, "GetSecret", g_variant_new("(o)", path), "((oayays))");
        if (!reply) return;
        g_autoptr(GVariant) encoded = g_variant_get_child_value(reply, 0);
        g_autoptr(SecretValue) value = secret_service_decode_dbus_secret(proxy, encoded);
        if (!value) return;
        gsize size = 0;
        const auto *bytes = secret_value_get(value, &size);
        if (!bytes || size == 0 || size > ExtensionSecrets::maxValueBytes) return;
        const QByteArrayView text(bytes, static_cast<qsizetype>(size));
        if (!text.isValidUtf8()) return;
        answer.value = ownedView(text);
        answer.result = Result::Ok;
    }

    void put(SecretService *proxy, const char *item, const char *collection)
    {
        g_autoptr(SecretValue) value = secret_value_new(task.value->bytes.constData(), task.value->bytes.size(), "text/plain; charset=utf-8");
        auto *encoded = secret_service_encode_dbus_secret(proxy, value);
        if (!encoded) return;
        if (item) {
            g_autoptr(GVariant) reply = call(item, itemInterface, "SetSecret",
                                            g_variant_new("(@(oayays))", encoded), "()", true);
            if (reply) answer.result = Result::Ok;
            return;
        }

        GVariantBuilder properties;
        g_variant_builder_init(&properties, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&properties, "{sv}", "org.freedesktop.Secret.Item.Label",
                              g_variant_new_string(task.hostBackend ? "Muzaiten scrobbler credential" : "Muzaiten extension credential"));
        g_variant_builder_add(&properties, "{sv}", "org.freedesktop.Secret.Item.Attributes", attributes());
        g_autoptr(GVariant) reply = call(collection, collectionInterface, "CreateItem",
            g_variant_new("(@a{sv}@(oayays)b)", g_variant_builder_end(&properties), encoded, task.operation == Operation::Put ? TRUE : FALSE), "(oo)", true);
        if (!reply) return;
        const char *created = nullptr, *prompt = nullptr;
        g_variant_get(reply, "(&o&o)", &created, &prompt);
        if (!g_str_equal(prompt, "/")) {
            finishObject(prompt, "org.freedesktop.Secret.Prompt", "Dismiss");
            answer.result = Result::Denied;
        }
        else if (!g_str_equal(created, "/")) answer.result = Result::Ok;
    }

    const Task &task;
    GCancellable *cancel;
    GCancellable *shutdownCancel;
    KeyringOrder &order;
    GDBusConnection *bus = nullptr;
    const char *destination = nullptr;
    Answer answer;
};

QString canonicalPath(const QString &path)
{
    if (path.isEmpty()) return {};
    // Resolve existing ancestors even before the helper creates its data directory.
    std::error_code absErr;
    const auto absPath = std::filesystem::absolute(std::filesystem::path(path.toStdString()), absErr);
    std::error_code error;
    const auto canonical = std::filesystem::weakly_canonical(absErr ? std::filesystem::path(path.toStdString()) : absPath, error);
    std::string chosen = (error ? absPath : canonical).lexically_normal().string();
    while (chosen.size() > 1 && chosen.back() == '/') {
        chosen.pop_back();
    }
    return QString::fromStdString(chosen);
}

QByteArray scopeFor(const QStringList &paths)
{
    muzaiten::native::Sha256Hasher hash;
    hash.update("org.11xx.muzaiten.extension.secrets.v1");
    for (const auto &path : paths) {
        hash.update(std::string_view("\0", 1));
        const QByteArray utf8 = canonicalPath(path).toUtf8();
        hash.update(std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
    }
    const auto digest = hash.finalizeBytes();
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

using Health = ExtensionSecretHealth;
Health healthFor(Result result)
{
    switch (result) {
    case Result::Ok:
    case Result::Missing: return Health::Ready;
    case Result::Locked: return Health::Locked;
    case Result::Denied: return Health::Denied;
    case Result::Unavailable: return Health::Unavailable;
    case Result::ReadOnly: return Health::ReadOnly;
    case Result::Damaged: return Health::Damaged;
    case Result::Unsupported: return Health::Unsupported;
    case Result::AuthenticationFailed: return Health::AuthenticationFailed;
    case Result::WrongProfile: return Health::WrongProfile;
    case Result::InvalidPassphrase:
    case Result::Conflict:
    case Result::VolatileDestination:
    case Result::Busy:
    case Result::Cancelled: return Health::Unchecked;
    }
    Q_UNREACHABLE();
}

using Epoch = std::shared_ptr<std::atomic_bool>;
using Memory = QHash<QByteArray, Value>;

struct Stores {
    QByteArray scope, vaultScope;
    QString stateRoot;
    ExtensionSecretVault::Unlocked vault;
    std::shared_ptr<KeyringOrder> keyring;
    Memory memory;

    Answer access(Backend backend, const Task &task, GCancellable *cancel, GCancellable *shutdownCancel) const
    {
        if (!task.current()) return {Result::Cancelled, {}, false};
        if (backend == Backend::Keyring) return KeyringCall(task, cancel, shutdownCancel, *keyring).run();
        if (backend == Backend::SessionMemory) {
            const auto value = memory.value(task.key);
            return {value ? Result::Ok : Result::Missing, value, false};
        }
        Value output;
        const auto result = ExtensionSecretVault::access(stateRoot, vaultScope, vault, task.key, task.operation,
            view(task.value), output, [&task] { return task.current(); });
        return {result, std::move(output), false};
    }
};

Answer putVerified(const Stores &stores, Backend destination, Task task, GCancellable *cancel, GCancellable *shutdownCancel)
{
    const auto expected = task.value;
    task.operation = Operation::Get;
    const auto existing = stores.access(destination, task, cancel, shutdownCancel);
    if (existing.result != Result::Ok && existing.result != Result::Missing) return existing;
    if (existing.result == Result::Ok && view(existing.value) != view(expected))
        return {Result::Conflict, {}, false};
    if (existing.result == Result::Missing || destination == Backend::Passphrase) {
        task.operation = Operation::PutIfMissing;
        const auto written = stores.access(destination, task, cancel, shutdownCancel);
        if (written.result != Result::Ok) return written;
    }

    task.operation = Operation::Get;
    task.value.reset();
    const auto verified = stores.access(destination, task, cancel, shutdownCancel);
    if (verified.result == Result::Missing
        || (verified.result == Result::Ok && view(verified.value) != view(expected)))
        return {Result::Conflict, {}, false};
    return {verified.result, {}, verified.uncertain};
}

ExtensionSecrets::SlotTransfer copySlot(const Stores &stores, Backend source, Backend destination, const QString &slot,
                                        Task task, GCancellable *cancel, GCancellable *shutdownCancel,
                                        bool removeVaultSource)
{
    const auto failed = [&slot](Result result) { return ExtensionSecrets::SlotTransfer{slot, result, {}}; };
    const auto original = stores.access(source, task, cancel, shutdownCancel);
    if (original.result != Result::Ok) return failed(original.result);

    task.persistentDestination = destination == Backend::Keyring;
    task.value = original.value;
    const auto verified = putVerified(stores, destination, task, cancel, shutdownCancel);
    if (verified.result != Result::Ok) return failed(verified.result);

    task.operation = Operation::Get;
    task.value.reset();
    auto report = failed(Result::Ok);
    if (removeVaultSource) {
        task.operation = Operation::DeleteIfEqual;
        task.value = original.value;
        report.sourceRemoval = stores.access(source, task, cancel, shutdownCancel).result;
        return report;
    }

    task.persistentDestination = false;
    const auto unchanged = stores.access(source, task, cancel, shutdownCancel);
    if (unchanged.result != Result::Ok)
        return failed(unchanged.result == Result::Missing ? Result::Conflict : unchanged.result);
    return view(unchanged.value) == view(original.value) ? report : failed(Result::Conflict);
}
}

class ExtensionSecrets::Impl {
public:
    Impl(ExtensionSecrets *owner, const QStringList &paths, const QString &stateRoot, Backend backend)
        : q(owner), ownerLoop(&muzaiten::core::currentOrQtBridgedEventLoop()),
          stores{scopeFor(paths), scopeFor(paths + QStringList{stateRoot}), canonicalPath(stateRoot), {},
                 std::make_shared<KeyringOrder>(), {}},
          status{backend, initialHealth(backend)} {}

    static Health initialHealth(Backend backend)
    {
        switch (backend) {
        case Backend::SessionMemory: return Health::Ready;
        case Backend::Passphrase: return Health::Locked;
        case Backend::Keyring: return Health::Unchecked;
        }
        Q_UNREACHABLE();
    }

    void notify() { if (q->changed) q->changed(); }

    void vaultResult(Result result)
    {
        vaultState.result = result;
        if (status.backend != Backend::Passphrase) return;
        // A missing file on unlock represents a locked, uncreated store.
        status.health = !stores.vault && result == Result::Missing ? Health::Locked : healthFor(result);
        if (status.health == Health::Unchecked)
            status.health = stores.vault ? Health::Ready : Health::Locked;
    }

    QByteArray slotKey(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                       const QString &slot) const
    {
        muzaiten::native::Sha256Hasher hash;
        hash.update(std::string_view(stores.scope.constData(), static_cast<size_t>(stores.scope.size())));
        for (const auto &field : {extension.toUtf8(), fingerprint, connection.toUtf8(), slot.toUtf8()}) {
            hash.update(std::string_view("\0", 1));
            hash.update(std::string_view(field.constData(), static_cast<size_t>(field.size())));
        }
        const std::string hex = hash.finalizeHex();
        return QByteArray(hex.data(), static_cast<qsizetype>(hex.size()));
    }

    QByteArray scrobblerKey(const QString &destination, const QString &incarnation) const
    {
        muzaiten::native::Sha256Hasher hash;
        hash.update("org.11xx.muzaiten.host.scrobbler.v1");
        hash.update(std::string_view(stores.scope.constData(), static_cast<size_t>(stores.scope.size())));
        const QByteArray destUtf8 = destination.toUtf8();
        hash.update(std::string_view(destUtf8.constData(), static_cast<size_t>(destUtf8.size())));
        hash.update(std::string_view("\0", 1));
        const QByteArray incUtf8 = incarnation.toUtf8();
        hash.update(std::string_view(incUtf8.constData(), static_cast<size_t>(incUtf8.size())));
        const std::string hex = hash.finalizeHex();
        return QByteArray(hex.data(), static_cast<qsizetype>(hex.size()));
    }

    template<typename Work, typename Done>
    void launch(muzaiten::native::Deadline deadline, Work work, Done done, bool extensionRequest = false, bool isTransfer = false)
    {
        using Output = std::invoke_result_t<Work, GCancellable *, GCancellable *>;
        running = true;
        transferRunning = isTransfer;
        cancelOnExtensionSwitch = extensionRequest;
        activeCancel = std::shared_ptr<GCancellable>(g_cancellable_new(), g_object_unref);
        const auto cancel = activeCancel;
        const auto stopCancel = shutdownCancel;
        auto timer = std::make_shared<muzaiten::native::NativeTimer>(*ownerLoop);
        timer->setSingleShot(true);
        timer->onTimeout([cancel] { g_cancellable_cancel(cancel.get()); });
        timer->start(static_cast<int>(qMax<qint64>(1, deadline.remainingTimeMs())));
        muzaiten::native::ThreadPool::global().submitTo(
            *ownerLoop,
            alive.token(),
            [work = std::move(work), cancel, stopCancel]() mutable {
                return work(cancel.get(), stopCancel.get());
            },
            [this, timer = std::move(timer), done = std::move(done)](Output output) mutable {
                timer->stop();
                running = false;
                transferRunning = false;
                activeCancel.reset();
                if (!stopped) done(std::move(output));
                dispatch();
            });
    }

    void dispatch()
    {
        if (running || stopped) return;
        while (!running && !pending.isEmpty()) {
            auto task = pending.dequeue();
            if (!task.current()) {
                task.reply(Result::Cancelled, {});
                continue;
            }
            const auto backend = task.hostBackend.value_or(status.backend);
            if (backend == Backend::SessionMemory) {
                session(task);
                continue;
            }
            if (backend == Backend::Passphrase && !stores.vault && !task.retiredCleanup) {
                task.reply(Result::Locked, {});
                continue;
            }

            const Stores worker{stores.scope, stores.vaultScope, stores.stateRoot,
                                backend == Backend::Passphrase ? stores.vault : nullptr, stores.keyring, {}};
            launch(task.deadline, [task, backend, worker](GCancellable *cancel, GCancellable *stopCancel) {
                if (task.retiredCleanup && backend == Backend::Passphrase && !worker.vault)
                    return Answer{ExtensionSecretVault::lockedSlotStatus(worker.stateRoot), {}, false};
                if (!task.verify) return worker.access(backend, task, cancel, stopCancel);
                QByteArray keyringOwner;
                auto verification = task;
                verification.pinnedKeyring = &keyringOwner;
                return putVerified(worker, backend, std::move(verification), cancel, stopCancel);
            }, [this, epoch = selection, task = Task{task.key, {}, task.operation, task.deadline, task.active, task.reply},
                backend, host = task.hostBackend.has_value()](const Answer &answer) {
                const bool deliver = task.current();
                // A lost acknowledgement blocks this slot even when the helper's request has expired.
                const auto health = deliver ? healthFor(answer.result)
                    : answer.uncertain ? Health::Unavailable : Health::Unchecked;
                if (!host && *epoch && health != Health::Unchecked && health != status.health) {
                    if (backend == Backend::Passphrase) vaultResult(answer.result);
                    else status.health = health;
                    notify();
                }
                if (deliver && task.current()) task.reply(answer.result, view(answer.value));
                else task.reply(Result::Cancelled, {});
            }, !task.hostBackend);
            return;
        }
    }

    void session(const Task &task)
    {
        auto &memory = task.hostBackend ? scrobblerMemory : stores.memory;
        switch (task.operation) {
        case Operation::Get: {
            const auto value = memory.value(task.key);
            task.reply(value ? Result::Ok : Result::Missing, view(value));
            return;
        }
        case Operation::Put:
            if (!memory.contains(task.key) && memory.size() >= maxMemorySlots) task.reply(Result::Busy, {});
            else {
                memory.insert(task.key, task.value);
                task.reply(Result::Ok, {});
            }
            return;
        case Operation::Delete:
            task.reply(memory.remove(task.key) ? Result::Ok : Result::Missing, {});
            return;
        case Operation::PutIfMissing:
            if (const auto existing = memory.value(task.key)) {
                task.reply(view(existing) == view(task.value) ? Result::Ok : Result::Conflict, {});
                return;
            }
            if (memory.size() >= maxMemorySlots) task.reply(Result::Busy, {});
            else {
                memory.insert(task.key, task.value);
                task.reply(Result::Ok, {});
            }
            return;
        case Operation::DeleteIfEqual:
            task.reply(Result::Unsupported, {});
            return;
        }
    }

    void resetVault()
    {
        *vaultEpoch = false;
        vaultEpoch = std::make_shared<std::atomic_bool>(true);
        stores.vault.reset();
        vaultState = {};
        if (status.backend == Backend::Passphrase) status.health = Health::Locked;
    }

    ExtensionSecrets *q;
    muzaiten::native::EventLoop *ownerLoop = nullptr;
    muzaiten::native::AliveGuard alive;
    Stores stores;
    ExtensionSecretStatus status;
    VaultState vaultState;
    bool running = false, stopped = false, transferRunning = false;
    bool cancelOnExtensionSwitch = false;
    std::shared_ptr<GCancellable> activeCancel;
    std::shared_ptr<GCancellable> shutdownCancel = std::shared_ptr<GCancellable>(g_cancellable_new(), g_object_unref);
    QQueue<Task> pending;
    Memory scrobblerMemory;
    Epoch selection = std::make_shared<std::atomic_bool>(true);
    Epoch vaultEpoch = std::make_shared<std::atomic_bool>(true);
};

void ExtensionSecrets::wipe(QByteArray &bytes)
{
    // Avoid triggering copy-on-write detach on shared or static buffers, which would
    // allocate and zero a fresh clone while leaving the original buffer intact.
    if (!bytes.isEmpty() && bytes.isDetached()) {
        sodium_memzero(bytes.data(), static_cast<size_t>(bytes.size()));
    }
    bytes = QByteArray();
}

void ExtensionSecrets::wipe(QString &text)
{
    if (!text.isEmpty() && text.isDetached()) {
        sodium_memzero(text.data(), static_cast<size_t>(text.size()) * sizeof(QChar));
    }
    text = QString();
}

void ExtensionSecrets::Sensitive::initFromView(QByteArrayView value)
{
    if (!value.isEmpty() && sodium_init() >= 0) {
        lockedData = static_cast<unsigned char *>(sodium_malloc(static_cast<size_t>(value.size())));
        if (lockedData) {
            lockedSize = value.size();
            std::memcpy(lockedData, value.data(), static_cast<size_t>(lockedSize));
            bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(lockedData), lockedSize);
            redactionHandle = muzaiten::SecretRedactor::global().registerProtectedValue(bytes);
            return;
        }
    }
    bytes = value.toByteArray();
    redactionHandle = muzaiten::SecretRedactor::global().registerProtectedValue(bytes);
}

ExtensionSecrets::Sensitive::Sensitive(QByteArray value)
{
    initFromView(value);
    wipe(value);
}

ExtensionSecrets::Sensitive::Sensitive(QByteArrayView value)
{
    initFromView(value);
}

ExtensionSecrets::Sensitive::~Sensitive()
{
    muzaiten::SecretRedactor::global().unregisterProtectedValue(redactionHandle);
    redactionHandle = 0;
    if (lockedData) {
        bytes = QByteArray();
        sodium_free(lockedData);
        lockedData = nullptr;
        lockedSize = 0;
    } else {
        wipe(bytes);
    }
}

ExtensionSecrets::Value ExtensionSecrets::passphrase(QString text)
{
    QByteArray encoded;
    if (text.size() <= maxPassphraseBytes && text.isValidUtf16() && !text.contains(QChar::Null)
        && !text.contains(u'\n') && !text.contains(u'\r')) {
        encoded = text.toUtf8();
        if (encoded.size() > maxPassphraseBytes) wipe(encoded);
    }
    // Qt owns additional input widget and platform buffers; wipe detached caller buffers in place.
    wipe(text);
    return encoded.isEmpty() ? Value{} : owned(std::move(encoded));
}

ExtensionSecrets::ExtensionSecrets(QStringList profilePaths, QString stateRoot, Backend backend)
    : d(std::make_unique<Impl>(this, profilePaths, stateRoot, backend)) {}
ExtensionSecrets::~ExtensionSecrets() { stop(); }

ExtensionSecretStatus ExtensionSecrets::status() const { return d->status; }
ExtensionSecrets::VaultState ExtensionSecrets::vaultState() const { return d->vaultState; }
bool ExtensionSecrets::vaultExists() const
{
    if (d->stores.vault) return true;
    std::error_code ec;
    const auto vaultPath = std::filesystem::path(d->stores.stateRoot.toStdString())
        / "extension-credentials" / "vault";
    return std::filesystem::exists(vaultPath, ec) && !ec;
}
bool ExtensionSecrets::idle() const { return !d->running && d->pending.isEmpty(); }

void ExtensionSecrets::selectBackend(Backend backend)
{
    if (d->stopped || d->status.backend == backend) return;
    *d->selection = false;
    if (d->cancelOnExtensionSwitch && d->activeCancel) g_cancellable_cancel(d->activeCancel.get());
    d->selection = std::make_shared<std::atomic_bool>(true);
    d->stores.memory.clear();
    d->status = {backend, Impl::initialHealth(backend)};
    if (backend == Backend::Passphrase && d->stores.vault) d->status.health = Health::Ready;
    d->notify();
    d->dispatch();
}

void ExtensionSecrets::openVault(bool create, Value passphrase)
{
    if (d->stopped || d->stores.vault || d->vaultState.opening) return;
    if (!passphrase || !idle()) {
        d->vaultResult(passphrase ? Result::Busy : Result::InvalidPassphrase);
        d->notify();
        if (vaultChanged) vaultChanged();
        return;
    }
    d->vaultState.opening = true;
    const muzaiten::native::Deadline deadline(8000);
    const auto epoch = d->vaultEpoch;
    d->launch(deadline, [root = d->stores.stateRoot, scope = d->stores.vaultScope, create, epoch, deadline,
                         passphrase = std::move(passphrase)](GCancellable *, GCancellable *) {
        return ExtensionSecretVault::open(root, scope, create, view(passphrase),
            [epoch, deadline] { return *epoch && !deadline.hasExpired(); });
    }, [this, epoch, deadline](const ExtensionSecretVault::Opened &opened) {
        if (!*epoch) return;
        d->vaultState.opening = false;
        const auto result = deadline.hasExpired() ? Result::Cancelled : opened.result;
        if (result == Result::Ok) d->stores.vault = opened.key;
        d->vaultState.unlocked = bool(d->stores.vault);
        d->vaultResult(result);
        d->notify();
        if (vaultChanged) vaultChanged();
    });
    d->notify();
    if (vaultChanged) vaultChanged();
}

void ExtensionSecrets::lockVault()
{
    if (d->stopped) return;
    d->resetVault();
    d->notify();
    if (vaultChanged) vaultChanged();
    d->dispatch();
}

void ExtensionSecrets::transfer(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                                const QStringList &registeredSlots, Backend source, Backend destination,
                                bool removeVaultSource, Active active, TransferReply reply)
{
    if (d->stopped || source != d->status.backend || source == destination || destination == Backend::SessionMemory
        || (removeVaultSource && source != Backend::Passphrase) || !active()) {
        reply({Result::Cancelled, {}});
        return;
    }
    if (!idle()) { reply({Result::Busy, {}}); return; }
    const bool usesVault = source == Backend::Passphrase || destination == Backend::Passphrase;
    if (usesVault && !d->stores.vault) { reply({Result::Locked, {}}); return; }

    Stores worker{d->stores.scope, d->stores.vaultScope, d->stores.stateRoot,
                  usesVault ? d->stores.vault : nullptr, d->stores.keyring, {}};
    QList<std::pair<QString, QByteArray>> keys;
    for (const auto &slot : registeredSlots) {
        auto key = d->slotKey(extension, fingerprint, connection, slot);
        if (source == Backend::SessionMemory)
            if (auto value = d->stores.memory.value(key)) worker.memory.insert(key, std::move(value));
        keys.append({slot, std::move(key)});
    }
    const muzaiten::native::Deadline deadline(30000);
    auto current = [selection = d->selection, vault = d->vaultEpoch, usesVault, active = std::move(active)] {
        return *selection && (!usesVault || *vault) && active();
    };
    d->launch(deadline, [keys = std::move(keys), worker = std::move(worker), current, deadline,
                         source, destination, removeVaultSource](GCancellable *cancel, GCancellable *stopCancel) {
        TransferReport report;
        QByteArray keyringOwner;
        for (const auto &[slot, key] : keys) {
            auto slotDeadline = muzaiten::native::Deadline(8000);
            if (deadline < slotDeadline) slotDeadline = deadline;
            Task task{key, {}, Operation::Get, slotDeadline, current, {}, &keyringOwner};
            report.entries.append(copySlot(worker, source, destination, slot, std::move(task), cancel, stopCancel, removeVaultSource));
        }
        return report;
    }, [current, reply = std::move(reply)](TransferReport report) {
        if (!current()) report.result = Result::Cancelled;
        reply(std::move(report));
    }, true, true);
}

void ExtensionSecrets::request(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                               const QString &slot, Operation operation, QByteArray value, muzaiten::native::Deadline deadline,
                               Active active, Reply reply)
{
    auto input = value.isEmpty() ? Value{} : owned(std::move(value));
    if (d->stopped || d->pending.size() + d->running >= maxPending) {
        reply(Result::Busy, {});
        return;
    }
    const bool passphrase = d->status.backend == Backend::Passphrase;
    Task task{d->slotKey(extension, fingerprint, connection, slot), std::move(input), operation, deadline,
        [selection = d->selection, vault = d->vaultEpoch, passphrase, active = std::move(active)] {
            return *selection && (!passphrase || *vault) && active();
        }, std::move(reply)};
    if (d->status.backend == Backend::SessionMemory && !d->transferRunning && d->pending.isEmpty()) {
        if (!task.current()) task.reply(Result::Cancelled, {});
        else d->session(task);
        return;
    }
    d->pending.enqueue(std::move(task));
    d->dispatch();
}

void ExtensionSecrets::discard(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                               const QString &slot, Backend backend, Reply reply)
{
    const auto key = d->slotKey(extension, fingerprint, connection, slot);
    if (backend == Backend::SessionMemory) {
        reply(d->stores.memory.remove(key) ? Result::Ok : Result::Missing, {});
        return;
    }
    if (d->stopped || d->pending.size() + d->running >= maxPending) { reply(Result::Busy, {}); return; }
    d->pending.enqueue({key, {}, Operation::Delete, muzaiten::native::Deadline(8000),
        [epoch = d->vaultEpoch, backend] { return backend != Backend::Passphrase || *epoch; },
        std::move(reply), nullptr, false, backend, false, false, true});
    d->dispatch();
}

void ExtensionSecrets::requestScrobbler(Backend backend, const QString &destination, const QString &incarnation,
                                        HostOperation operation, Value value, Active active, Reply reply)
{
    if (d->stopped || d->pending.size() + d->running >= maxPending) {
        reply(Result::Busy, {});
        return;
    }
    const bool vault = backend == Backend::Passphrase;
    Operation access = Operation::Get;
    if (operation == HostOperation::Copy) access = Operation::PutIfMissing;
    if (operation == HostOperation::Delete) access = Operation::Delete;
    const bool verify = operation == HostOperation::Copy;
    const bool probeDestination = operation == HostOperation::Probe;
    Task task{d->scrobblerKey(destination, incarnation), std::move(value), access,
        muzaiten::native::Deadline(8000),
        [epoch = d->vaultEpoch, vault, active = std::move(active)] { return (!vault || *epoch) && active(); },
        std::move(reply), nullptr, backend == Backend::Keyring && operation != HostOperation::Delete, backend, verify,
        probeDestination};
    if (backend == Backend::SessionMemory && !d->transferRunning && d->pending.isEmpty()) {
        if (!task.current()) task.reply(Result::Cancelled, {});
        else d->session(task);
        return;
    }
    d->pending.enqueue(std::move(task));
    d->dispatch();
}

void ExtensionSecrets::stop()
{
    if (d->stopped) return;
    d->stopped = true;
    d->alive.invalidate();
    *d->selection = false;
    if (d->shutdownCancel) g_cancellable_cancel(d->shutdownCancel.get());
    if (d->activeCancel) g_cancellable_cancel(d->activeCancel.get());
    d->resetVault();
    d->pending.clear();
    d->scrobblerMemory.clear();
    d->stores.memory.clear();
}
