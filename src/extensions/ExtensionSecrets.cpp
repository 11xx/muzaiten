// Include GLib before Qt's keyword macros.
#define SECRET_API_SUBJECT_TO_CHANGE
#include <libsecret/secret.h>

#include "extensions/ExtensionSecrets.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHash>
#include <QQueue>
#include <QSet>
#include <QTimer>
#include <QtConcurrentRun>
#include <atomic>
#include <filesystem>

namespace {
using Operation = ExtensionSecrets::Operation;
using Result = ExtensionSecrets::Result;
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
    QByteArray key, value;
    Operation operation;
    QDeadlineTimer deadline;
    ExtensionSecrets::Active active;
    ExtensionSecrets::Reply reply;
    bool current() const { return !deadline.hasExpired() && active(); }
};

struct Answer {
    Result result = Result::Unavailable;
    QByteArray value;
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
    KeyringCall(const Task &request, GCancellable *cancellable, KeyringOrder &ordering)
        : task(request), cancel(cancellable), order(ordering) {}
    Answer run()
    {
        if (!task.current()) return {Result::Cancelled, {}, {}};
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
        if (unlockedCount + lockedCount > 1) return answer;
        if (lockedCount) return {Result::Locked, {}, {}};
        const char *item = nullptr;
        if (unlockedCount) g_variant_get_child(unlocked, 0, "&o", &item);
        if (item && task.operation == Operation::Delete) return remove(item);

        // A search with no match must still distinguish a locked or inaccessible default collection.
        const char *collection = nullptr;
        g_autoptr(GVariant) alias = nullptr;
        if (!item) {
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
            if (task.operation != Operation::Put) return {Result::Missing, {}, {}};
        }
        if (!task.current()) return {Result::Cancelled, {}, {}};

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
    int remaining() const { return static_cast<int>(qMax<qint64>(1, task.deadline.remainingTime())); }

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
                                                  remaining(), mutation ? nullptr : cancel, &error);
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
        answer.value = QByteArray(bytes, static_cast<qsizetype>(size));
        answer.result = Result::Ok;
    }

    void put(SecretService *proxy, const char *item, const char *collection)
    {
        g_autoptr(SecretValue) value = secret_value_new(task.value.constData(), task.value.size(), "text/plain; charset=utf-8");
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
                              g_variant_new_string("Muzaiten extension credential"));
        g_variant_builder_add(&properties, "{sv}", "org.freedesktop.Secret.Item.Attributes", attributes());
        g_autoptr(GVariant) reply = call(collection, collectionInterface, "CreateItem",
            g_variant_new("(@a{sv}@(oayays)b)", g_variant_builder_end(&properties), encoded, TRUE), "(oo)", true);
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
    KeyringOrder &order;
    GDBusConnection *bus = nullptr;
    const char *destination = nullptr;
    Answer answer;
};

QByteArray scopeFor(const QStringList &paths)
{
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArrayView("org.11xx.muzaiten.extension.secrets.v1"));
    for (const auto &path : paths) {
        const QFileInfo info(path);
        hash.addData(QByteArrayView("\0", 1));
        if (!path.isEmpty()) {
            // Resolve existing ancestors even before the helper creates its data directory.
            std::error_code error;
            const auto canonical = std::filesystem::weakly_canonical(info.filesystemAbsoluteFilePath(), error);
            const auto resolved = error ? info.absoluteFilePath() : QFileInfo(canonical).filePath();
            hash.addData(QDir::cleanPath(resolved).toUtf8());
        }
    }
    return hash.result();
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
    case Result::Busy:
    case Result::Cancelled: return Health::Unchecked;
    }
    Q_UNREACHABLE();
}
}

class ExtensionSecrets::Impl {
public:
    Impl(ExtensionSecrets *owner, const QStringList &paths, ExtensionSecretBackend backend)
        : q(owner), scope(scopeFor(paths)), status{backend, backend == ExtensionSecretBackend::SessionMemory
                                                       ? Health::Ready : Health::Unchecked} {}

    void dispatch()
    {
        if (running || stopped) return;
        while (!pending.isEmpty()) {
            auto task = pending.dequeue();
            if (!task.current()) {
                task.reply(Result::Cancelled, {});
                continue;
            }
            if (status.backend == ExtensionSecretBackend::SessionMemory) {
                session(task);
                continue;
            }
            running = true;
            auto *watch = new QFutureWatcher<Answer>(q);
            activeCancel = std::shared_ptr<GCancellable>(g_cancellable_new(), g_object_unref);
            const auto cancel = activeCancel;
            auto *timer = new QTimer(watch);
            timer->setSingleShot(true);
            timer->setTimerType(Qt::PreciseTimer);
            QObject::connect(timer, &QTimer::timeout, watch, [cancel] { g_cancellable_cancel(cancel.get()); });
            QObject::connect(watch, &QFutureWatcher<Answer>::finished, q, [this, watch, task, epoch = selection] {
                running = false;
                activeCancel.reset();
                auto answer = watch->result();
                watch->deleteLater();
                const bool deliver = !stopped && task.current();
                const auto health = deliver ? healthFor(answer.result) : answer.uncertain ? Health::Unavailable : Health::Unchecked;
                if (*epoch && !stopped && health != Health::Unchecked && health != status.health) {
                    status.health = health;
                    if (q->changed) q->changed();
                }
                if (!deliver) answer = {Result::Cancelled, {}, {}};
                task.reply(answer.result, std::move(answer.value));
                dispatch();
            });
            timer->start(static_cast<int>(task.deadline.remainingTime()));
            watch->setFuture(QtConcurrent::run([task = std::move(task), cancel, order = keyringOrder] {
                return KeyringCall(task, cancel.get(), *order).run();
            }));
            return;
        }
    }

    void session(const Task &task)
    {
        const auto key = task.key;
        switch (task.operation) {
        case Operation::Get: {
            const auto found = memory.constFind(key);
            if (found == memory.cend()) task.reply(Result::Missing, {});
            else task.reply(Result::Ok, *found);
            return;
        }
        case Operation::Put:
            if (!memory.contains(key) && memory.size() >= maxMemorySlots) task.reply(Result::Busy, {});
            else {
                memory.insert(key, task.value);
                task.reply(Result::Ok, {});
            }
            return;
        case Operation::Delete:
            task.reply(memory.remove(key) ? Result::Ok : Result::Missing, {});
            return;
        }
    }

    ExtensionSecrets *q;
    const QByteArray scope;
    ExtensionSecretStatus status;
    bool running = false, stopped = false;
    std::shared_ptr<KeyringOrder> keyringOrder = std::make_shared<KeyringOrder>();
    std::shared_ptr<GCancellable> activeCancel;
    QQueue<Task> pending;
    QHash<QByteArray, QByteArray> memory;
    std::shared_ptr<std::atomic_bool> selection = std::make_shared<std::atomic_bool>(true);
};

ExtensionSecrets::ExtensionSecrets(QStringList profilePaths, ExtensionSecretBackend backend)
    : d(std::make_unique<Impl>(this, profilePaths, backend)) {}
ExtensionSecrets::~ExtensionSecrets() { stop(); }

ExtensionSecretStatus ExtensionSecrets::status() const { return d->status; }
bool ExtensionSecrets::idle() const { return !d->running && d->pending.isEmpty(); }
void ExtensionSecrets::selectBackend(ExtensionSecretBackend backend)
{
    if (d->stopped || d->status.backend == backend) return;
    *d->selection = false;
    if (d->activeCancel) g_cancellable_cancel(d->activeCancel.get());
    d->selection = std::make_shared<std::atomic_bool>(true);
    d->memory.clear();
    d->status = {backend, backend == ExtensionSecretBackend::SessionMemory ? Health::Ready : Health::Unchecked};
    if (changed) changed();
    d->dispatch();
}

void ExtensionSecrets::request(const QString &extension, const QByteArray &fingerprint, const QString &connection,
                               const QString &slot, Operation operation, QByteArray value, QDeadlineTimer deadline,
                               Active active, Reply reply)
{
    if (d->stopped || d->pending.size() + d->running >= maxPending) {
        reply(Result::Busy, {});
        return;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(d->scope);
    for (const auto &field : {extension.toUtf8(), fingerprint, connection.toUtf8(), slot.toUtf8()}) {
        hash.addData(QByteArrayView("\0", 1));
        hash.addData(field);
    }
    d->pending.enqueue({hash.result().toHex(), std::move(value), operation, deadline,
        [selection = d->selection, active = std::move(active)] { return *selection && active(); }, std::move(reply)});
    d->dispatch();
}

void ExtensionSecrets::stop()
{
    d->stopped = true;
    *d->selection = false;
    if (d->activeCancel) g_cancellable_cancel(d->activeCancel.get());
    d->pending.clear();
    d->memory.clear();
}
