#include "RuntimeFixture.h"
#include "NavigationFixture.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "app/AppPaths.h"
#include "core/MediaRef.h"
#include "extensions/ExtensionSecretVault.h"
#define private public
#include "extensions/ExtensionHost.h"
#undef private
#include "extensions/ExtensionOutbox.h"
#include <QSqlQuery>
#include "player/PlaybackSessionEvent.h"
#include "ui/ExtensionsDialog.h"
#include "ui/ScrobbleCredentialsDialog.h"

#include <QComboBox>
#include <QDesktopServices>
#include <QMessageBox>
#include <QNetworkProxy>
#include <QSslConfiguration>
#include <QTcpServer>
#include <QTcpSocket>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusVirtualObject>
#include <QDBusVariant>
#include <QMessageAuthenticationCode>
#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDialogButtonBox>
#include <QInputDialog>
#include <QLineEdit>
#include <QPushButton>
#include <QToolButton>
#include <QSemaphore>
#include <QThreadPool>
#include <QtConcurrentRun>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <cerrno>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <QLabel>

using namespace Qt::StringLiterals;

struct SecretTransfer {
    QDBusObjectPath session;
    QByteArray parameters;
    QByteArray value;
    QString contentType;
};
Q_DECLARE_METATYPE(SecretTransfer)

QDBusArgument &operator<<(QDBusArgument &arg, const SecretTransfer &secret)
{
    arg.beginStructure();
    arg << secret.session << secret.parameters << secret.value << secret.contentType;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, SecretTransfer &secret)
{
    arg.beginStructure();
    arg >> secret.session >> secret.parameters >> secret.value >> secret.contentType;
    arg.endStructure();
    return arg;
}

namespace {
const auto first = u"fixture.first"_s;
const auto second = u"fixture.second"_s;
const auto slot = u"credential"_s;

class Fixture {
public:
    RuntimeFixture runtime;
    const QDir root{qEnvironmentVariable("MUZAITEN_STATE_ROOT")};
    ExtensionHost *host() { return runtime.core().extensionHost(); }

    bool add(const QString &id, const QString &version = u"1"_s, const QString &probeSlot = {})
    {
        const auto dir = root.filePath(u"data/extensions"_s);
        if (!QDir().mkpath(dir)) return false;
        QJsonArray secretSlots{slot, u"other"_s};
        if (!probeSlot.isEmpty()) secretSlots.append(probeSlot);
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, id}, {u"version"_s, version},
            {u"executable"_s, qEnvironmentVariable("MUZAITEN_SECRETS_FIXTURE")}, {u"args"_s, QJsonArray{id, version}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"work.status"_s, u"playback.report"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"secrets"_s}}, {u"secret_slots"_s, secretSlots},
            {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"fixture"_s}, {u"label"_s, u"Fixture"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s}}}}};
        QFile file(QDir(dir).filePath(id + u".extension.json"_s));
        const auto bytes = QJsonDocument(manifest).toJson();
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
    }
    bool start()
    {
        return runtime.start() && QTest::qWaitFor([this] {
            return host()->handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool();
        });
    }
    ExtensionStatus status(const QString &id = first)
    {
        for (const auto &candidate : host()->extensions()) if (candidate.id == id) return candidate;
        return {};
    }
    ExtensionConnectionStatus connection(const QString &id = first)
    {
        for (const auto &row : status(id).connections) if (!row.retired) return row;
        return {};
    }
    bool command(const QString &name, const QString &id, QJsonObject params = {})
    {
        params.insert(u"id"_s, id);
        return host()->handleIpc(u"extensions-"_s + name, params).value(u"ok"_s).toBool();
    }
    bool connectHelper(const QString &id = first) { return command(u"connect"_s, id); }
    bool grant(const QString &id = first, bool secrets = true)
    {
        return host()->setEnabled(id, true, false, secrets ? QStringList{u"secrets"_s} : QStringList{});
    }
    QJsonObject storage() { return host()->handleIpc(u"extensions-status"_s, {}).value(u"secret_storage"_s).toObject(); }

    std::shared_ptr<QString> invoke(QJsonObject input, const QString &id = first)
    {
        auto observed = std::make_shared<QString>();
        host()->invokeAction(id, u"fixture"_s, input, [observed](Async::Result<ActionResult> response) {
            *observed = response.ok() ? response.value->message : u"host-error"_s;
        });
        return observed;
    }
    QString run(QJsonObject input, const QString &id = first)
    {
        const auto observed = invoke(std::move(input), id);
        return QTest::qWaitFor([observed] { return !observed->isEmpty(); }, 6500) ? *observed : u"no-reply"_s;
    }
    QString call(const QString &operation, const QString &expect = {}, const QString &id = first,
                 const QString &name = slot)
    {
        return run({{u"op"_s, operation}, {u"expect"_s, expect}, {u"slot"_s, name}}, id);
    }
    void retainWork()
    {
        PlaybackSessionEvent event;
        event.trackPath = MediaRef{first, u"fixture-item"_s}.toUri();
        event.sessionId = u"synthetic-session"_s;
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = 456;
        host()->recordSessionEvent(event);
    }
};

QByteArray aes128CbcEncrypt(QByteArrayView key, QByteArrayView iv, QByteArrayView plaintext)
{
    static constexpr std::array<uint8_t, 256> sbox = {
        0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
        0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
        0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
        0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
        0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
        0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
        0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
        0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
        0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
        0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
        0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
        0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
        0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
        0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
        0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
        0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
    };
    static constexpr std::array<uint8_t, 10> rcon = {
        0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36,
    };
    const auto xtime = [](uint8_t x) -> uint8_t {
        return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
    };

    std::array<uint8_t, 176> roundKeys{};
    for (int i = 0; i < 16; ++i) roundKeys[static_cast<size_t>(i)] = static_cast<uint8_t>(key[i]);
    for (int word = 4; word < 44; ++word) {
        std::array<uint8_t, 4> tmp{
            roundKeys[static_cast<size_t>(4 * (word - 1) + 0)],
            roundKeys[static_cast<size_t>(4 * (word - 1) + 1)],
            roundKeys[static_cast<size_t>(4 * (word - 1) + 2)],
            roundKeys[static_cast<size_t>(4 * (word - 1) + 3)],
        };
        if (word % 4 == 0) {
            tmp = {sbox[tmp[1]], sbox[tmp[2]], sbox[tmp[3]], sbox[tmp[0]]};
            tmp[0] ^= rcon[static_cast<size_t>(word / 4 - 1)];
        }
        for (int b = 0; b < 4; ++b) {
            roundKeys[static_cast<size_t>(4 * word + b)] =
                roundKeys[static_cast<size_t>(4 * (word - 4) + b)] ^ tmp[static_cast<size_t>(b)];
        }
    }

    const auto encryptBlock = [&](std::array<uint8_t, 16> &state) {
        const auto addRoundKey = [&](int round) {
            for (int i = 0; i < 16; ++i)
                state[static_cast<size_t>(i)] ^= roundKeys[static_cast<size_t>(16 * round + i)];
        };
        addRoundKey(0);
        for (int round = 1; round <= 10; ++round) {
            for (auto &byte : state) byte = sbox[byte];
            const std::array<uint8_t, 16> shifted{
                state[0], state[5], state[10], state[15],
                state[4], state[9], state[14], state[3],
                state[8], state[13], state[2], state[7],
                state[12], state[1], state[6], state[11],
            };
            state = shifted;
            if (round < 10) {
                for (int col = 0; col < 4; ++col) {
                    const size_t o = static_cast<size_t>(4 * col);
                    const uint8_t a0 = state[o], a1 = state[o + 1], a2 = state[o + 2], a3 = state[o + 3];
                    const uint8_t t = a0 ^ a1 ^ a2 ^ a3;
                    state[o + 0] = a0 ^ t ^ xtime(a0 ^ a1);
                    state[o + 1] = a1 ^ t ^ xtime(a1 ^ a2);
                    state[o + 2] = a2 ^ t ^ xtime(a2 ^ a3);
                    state[o + 3] = a3 ^ t ^ xtime(a3 ^ a0);
                }
            }
            addRoundKey(round);
        }
    };

    const qsizetype padLen = 16 - (plaintext.size() % 16);
    QByteArray padded;
    padded.reserve(plaintext.size() + padLen);
    padded.append(plaintext);
    padded.append(padLen, static_cast<char>(padLen));

    std::array<uint8_t, 16> prev{};
    for (int i = 0; i < 16; ++i) prev[static_cast<size_t>(i)] = static_cast<uint8_t>(iv[i]);

    QByteArray output;
    output.reserve(padded.size());
    for (qsizetype offset = 0; offset < padded.size(); offset += 16) {
        std::array<uint8_t, 16> block{};
        for (int i = 0; i < 16; ++i)
            block[static_cast<size_t>(i)] = static_cast<uint8_t>(padded[offset + i]) ^ prev[static_cast<size_t>(i)];
        encryptBlock(block);
        prev = block;
        output.append(reinterpret_cast<const char *>(block.data()), 16);
    }
    return output;
}

QByteArray deriveDhSessionKey(QByteArrayView clientPublicKey)
{
    // With server private exponent b = 1 and generator g = 2 over RFC 2409
    // Second Oakley Group (1024-bit MODP), the server public key is 2 and
    // the shared secret is the client public key left-padded to 128 bytes.
    QByteArray ikm(128, '\0');
    const qsizetype copySize = qMin<qsizetype>(clientPublicKey.size(), 128);
    std::memcpy(ikm.data() + (128 - copySize), clientPublicKey.data() + (clientPublicKey.size() - copySize),
                static_cast<size_t>(copySize));
    const QByteArray prk = QMessageAuthenticationCode::hash(ikm, QByteArray(32, '\0'), QCryptographicHash::Sha256);
    const QByteArray okm = QMessageAuthenticationCode::hash(QByteArray(1, '\x01'), prk, QCryptographicHash::Sha256);
    return okm.left(16);
}

class FaultService final : public QDBusVirtualObject {
public:
    enum Mode {
        Denied,
        Locked,
        LockedDefault,
        HoldSearch,
        DeletePrompt,
        HoldDelete,
        DeleteUnprompted,
        VolatileDefault,
        PersistentDefault,
        PersistentItemVolatileDefault,
        PersistentItemPersistentDefault,
        VolatileItemVolatileDefault,
    };
    Mode mode = Denied;
    int searches = 0, deletes = 0, continuationCalls = 0, dismissed = 0, secretReadAttempts = 0, sessionsClosed = 0;
    QString persistentSlot;
    QString lastSearchedSlot;
    QStringList searchedSlots;
    QByteArray persistentSecret = QByteArrayLiteral("synthetic-persistent-keyring-secret");
    QByteArray sessionAesKey;
    QDBusMessage held;
    explicit FaultService(QString name)
        : busName(std::move(name)), bus(QDBusConnection::connectToBus(QDBusConnection::SessionBus, busName))
    {
        qDBusRegisterMetaType<SecretTransfer>();
    }
    ~FaultService() override { stop(); }
    bool start()
    {
        return bus.registerVirtualObject(u"/org/freedesktop/secrets"_s, this, QDBusConnection::SubPath)
            && bus.registerService(u"org.freedesktop.secrets"_s);
    }
    void stop()
    {
        if (!bus.isConnected()) return;
        bus.unregisterService(u"org.freedesktop.secrets"_s);
        QDBusConnection::disconnectFromBus(busName);
        bus = QDBusConnection(QString());
    }
    QString introspect(const QString &) const override { return {}; }
    static QVariantList matches(bool unlocked, bool locked,
                                const QString &path = u"/org/freedesktop/secrets/collection/fixture/item"_s)
    {
        const QList<QDBusObjectPath> item{QDBusObjectPath(path)};
        return {QVariant::fromValue(unlocked ? item : QList<QDBusObjectPath>{}),
                QVariant::fromValue(locked ? item : QList<QDBusObjectPath>{})};
    }
    static QString extractSlot(const QDBusMessage &message)
    {
        if (message.arguments().isEmpty() || !message.arguments().first().canConvert<QDBusArgument>()) return {};
        const auto map = message.arguments().first().value<QDBusArgument>();
        QString slot;
        map.beginMap();
        while (!map.atEnd()) {
            QString key, value;
            map.beginMapEntry();
            map >> key >> value;
            map.endMapEntry();
            if (key == u"org.11xx.muzaiten.slot"_s) slot = value;
        }
        map.endMap();
        return slot;
    }
    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override
    {
        if (message.member() == u"SearchItems"_s) {
            ++searches;
            lastSearchedSlot = extractSlot(message);
            searchedSlots.append(lastSearchedSlot);
            if (mode == Denied)
                return connection.send(message.createErrorReply(QDBusError::AccessDenied, u"fixture refusal"_s));
            if (mode == HoldSearch) {
                held = message;
                return true;
            }
            if (mode == PersistentItemVolatileDefault || mode == PersistentItemPersistentDefault) {
                const bool hit = persistentSlot.isEmpty() || lastSearchedSlot == persistentSlot;
                return connection.send(message.createReply(
                    matches(hit, false, u"/org/freedesktop/secrets/collection/login/item"_s)));
            }
            if (mode == VolatileItemVolatileDefault) {
                return connection.send(message.createReply(
                    matches(true, false, u"/org/freedesktop/secrets/collection/session/item"_s)));
            }
            if (mode == DeleteUnprompted) {
                const QList<QDBusObjectPath> items{QDBusObjectPath(u"/org/freedesktop/secrets/collection/login/one"_s),
                                                   QDBusObjectPath(u"/org/freedesktop/secrets/collection/login/two"_s)};
                return connection.send(message.createReply({QVariant::fromValue(items),
                                                            QVariant::fromValue(QList<QDBusObjectPath>{})}));
            }
            return connection.send(message.createReply(matches(mode == DeletePrompt || mode == HoldDelete, mode == Locked)));
        }
        if (message.member() == u"Delete"_s) {
            ++deletes;
            if (mode == DeleteUnprompted)
                return connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(u"/"_s))));
            if (mode == HoldDelete) {
                held = message;
                return true;
            }
            return connection.send(message.createReply(QVariant::fromValue(
                QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))));
        }
        if (message.member() == u"Dismiss"_s) {
            ++dismissed;
            return connection.send(message.createReply());
        }
        ++continuationCalls;
        if (mode == LockedDefault && message.member() == u"ReadAlias"_s)
            return connection.send(message.createReply(QVariant::fromValue(
                QDBusObjectPath(u"/org/freedesktop/secrets/collection/fixture"_s))));
        if (mode == LockedDefault && message.member() == u"Get"_s)
            return connection.send(message.createReply(QVariant::fromValue(QDBusVariant(true))));
        const bool aliasMode = mode == VolatileDefault || mode == PersistentDefault
            || mode == PersistentItemVolatileDefault || mode == PersistentItemPersistentDefault
            || mode == VolatileItemVolatileDefault;
        const bool volatileDefault = mode == VolatileDefault || mode == PersistentItemVolatileDefault
            || mode == VolatileItemVolatileDefault;
        if (aliasMode && message.member() == u"ReadAlias"_s) {
            const auto name = message.arguments().value(0).toString();
            const QString path = volatileDefault || name == u"session"_s
                ? u"/org/freedesktop/secrets/collection/session"_s
                : u"/org/freedesktop/secrets/collection/login"_s;
            return connection.send(message.createReply(QVariant::fromValue(QDBusObjectPath(path))));
        }
        if (aliasMode && message.member() == u"GetAll"_s) {
            const QList<QDBusObjectPath> collections{
                QDBusObjectPath(u"/org/freedesktop/secrets/collection/login"_s),
                QDBusObjectPath(u"/org/freedesktop/secrets/collection/session"_s),
            };
            const QVariantMap properties{{u"Collections"_s, QVariant::fromValue(collections)}};
            return connection.send(message.createReply(QVariant::fromValue(properties)));
        }
        if (aliasMode && message.member() == u"Get"_s) {
            if (message.arguments().value(1).toString() == u"Collections"_s) {
                const QList<QDBusObjectPath> collections{
                    QDBusObjectPath(u"/org/freedesktop/secrets/collection/login"_s),
                    QDBusObjectPath(u"/org/freedesktop/secrets/collection/session"_s),
                };
                return connection.send(message.createReply(QVariant::fromValue(QDBusVariant(QVariant::fromValue(collections)))));
            }
            return connection.send(message.createReply(QVariant::fromValue(QDBusVariant(false))));
        }
        if (aliasMode && message.member() == u"OpenSession"_s) {
            const QString algorithm = message.arguments().value(0).toString();
            const QByteArray clientKey = qvariant_cast<QDBusVariant>(message.arguments().value(1)).variant().toByteArray();
            if (algorithm != u"dh-ietf1024-sha256-aes128-cbc-pkcs7"_s || clientKey.isEmpty() || clientKey.size() > 128)
                return connection.send(message.createErrorReply(QDBusError::NotSupported, u"unsupported algorithm"_s));
            sessionAesKey = deriveDhSessionKey(clientKey);
            return connection.send(message.createReply(QVariantList{
                QVariant::fromValue(QDBusVariant(QByteArray(1, '\x02'))),
                QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/session/fixture"_s)),
            }));
        }
        if (aliasMode && message.member() == u"GetSecret"_s) {
            ++secretReadAttempts;
            const auto session = qvariant_cast<QDBusObjectPath>(message.arguments().value(0));
            if (session.path() != u"/org/freedesktop/secrets/session/fixture"_s || sessionAesKey.size() != 16)
                return connection.send(message.createErrorReply(QDBusError::InvalidArgs, u"invalid session"_s));
            const QByteArray iv("\x10\x21\x32\x43\x54\x65\x76\x87\x98\xa9\xba\xcb\xdc\xed\xfe\x0f", 16);
            const SecretTransfer transfer{
                session,
                iv,
                aes128CbcEncrypt(sessionAesKey, iv, persistentSecret),
                u"text/plain; charset=utf-8"_s,
            };
            return connection.send(message.createReply(QVariant::fromValue(transfer)));
        }
        if (aliasMode && message.member() == u"Close"_s) {
            sessionAesKey.clear();
            ++sessionsClosed;
            return connection.send(message.createReply());
        }
        return connection.send(message.createErrorReply(QDBusError::UnknownMethod, u"unexpected call"_s));
    }
    bool release(const QVariantList &reply)
    {
        const bool sent = bus.send(held.createReply(reply));
        held = {};
        return sent;
    }
private:
    QString busName;
    QDBusConnection bus;
};

bool lockDefaultCollection()
{
    const auto service = u"org.freedesktop.secrets"_s;
    const auto path = u"/org/freedesktop/secrets"_s;
    const auto interface = u"org.freedesktop.Secret.Service"_s;
    const auto bus = QDBusConnection::sessionBus();
    auto alias = QDBusMessage::createMethodCall(service, path, interface, u"ReadAlias"_s);
    alias << u"default"_s;
    const auto collection = bus.call(alias, QDBus::Block, 2000);
    if (collection.type() != QDBusMessage::ReplyMessage || collection.arguments().size() != 1) return false;
    const auto object = qvariant_cast<QDBusObjectPath>(collection.arguments().first());
    if (object.path().isEmpty() || object.path() == u"/"_s) return false;
    auto lock = QDBusMessage::createMethodCall(service, path, interface, u"Lock"_s);
    lock << QVariant::fromValue(QList<QDBusObjectPath>{object});
    return bus.call(lock, QDBus::Block, 2000).type() == QDBusMessage::ReplyMessage;
}

bool choose(ExtensionsDialog &manager, int index)
{
    auto *combo = manager.findChild<QComboBox *>(u"extensionSecretBackend"_s);
    if (!combo || !QTest::qWaitFor([combo] { return combo->isEnabled(); })) return false;
    if (combo->currentIndex() == index) return false;
    combo->setFocus();
    QTest::keyClick(combo, index == 2 ? Qt::Key_End : index == 0 ? Qt::Key_Home
        : combo->currentIndex() == 0 ? Qt::Key_Down : Qt::Key_Up);
    return QTest::qWaitFor([combo, index] { return combo->isEnabled() && combo->currentIndex() == index; });
}

const auto passphrase = u"synthetic-vault-passphrase é e\u0301 🛰   "_s;

bool ensureVaultVisible(ExtensionsDialog &manager)
{
    auto *toggle = manager.findChild<QPushButton *>(u"extensionVaultToggle"_s);
    auto *create = manager.findChild<QPushButton *>(u"extensionVaultCreate"_s);
    if (toggle && create && !create->isVisibleTo(&manager)) {
        QTest::mouseClick(toggle, Qt::LeftButton);
        return QTest::qWaitFor([create, &manager] { return create->isVisibleTo(&manager); });
    }
    return true;
}

bool vaultAction(ExtensionsDialog &manager, bool create, const QString &text, const QString &confirmation = {},
                 bool accepts = true)
{
    if (!ensureVaultVisible(manager)) return false;
    auto *button = manager.findChild<QPushButton *>(create ? u"extensionVaultCreate"_s : u"extensionVaultUnlock"_s);
    if (!button || !QTest::qWaitFor([button] { return button->isEnabled(); })) return false;
    bool exercised = false;
    QTimer::singleShot(0, &manager, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        const auto cancel = qScopeGuard([dialog] { if (dialog->isVisible()) dialog->reject(); });
        auto *input = dialog->findChild<QLineEdit *>(u"extensionVaultPassphrase"_s);
        auto *confirm = dialog->findChild<QLineEdit *>(u"extensionVaultConfirm"_s);
        auto *apply = dialog->findChild<QPushButton *>(u"extensionVaultApply"_s);
        if (dialog->objectName() != u"extensionVaultPrompt"_s || !input || !apply || (create && !confirm)
            || input->echoMode() != QLineEdit::Password) return;
        input->setText(text);
        if (confirm) confirm->setText(confirmation);
        QTest::mouseClick(apply, Qt::LeftButton);
        exercised = dialog->isVisible() != accepts;
    });
    QTest::mouseClick(button, Qt::LeftButton);
    return exercised;
}

bool lockVault(ExtensionsDialog &manager)
{
    if (!ensureVaultVisible(manager)) return false;
    auto *button = manager.findChild<QPushButton *>(u"extensionVaultLock"_s);
    if (!button || !QTest::qWaitFor([button] { return button->isEnabled(); })) return false;
    QTest::mouseClick(button, Qt::LeftButton);
    return QTest::qWaitFor([button] { return !button->isEnabled(); });
}

QString copyNative(ExtensionsDialog &manager, int destination, bool accept = true)
{
    if (!ensureVaultVisible(manager)) return {};
    auto *button = manager.findChild<QPushButton *>(u"extensionCopyCredentials"_s);
    auto *status = manager.findChild<QLabel *>(u"extensionCopyStatus"_s);
    if (!button || !status || !QTest::qWaitFor([button] { return button->isEnabled(); })) return {};
    QTimer::singleShot(0, &manager, [destination, accept] {
        auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        auto *choices = dialog->findChild<QComboBox *>();
        if (!choices || destination >= choices->count() || !accept) { dialog->reject(); return; }
        choices->setCurrentIndex(destination);
        dialog->accept();
    });
    QTest::mouseClick(button, Qt::LeftButton);
    if (!accept) return u"cancelled"_s;
    if (!QTest::qWaitFor([status] { return status->text().startsWith(u"Copy results for "_s); }, 35000))
        return {};
    return status->text();
}

QString vaultFile(const Fixture &f)
{
    return f.root.filePath(u"state/extension-credentials/vault"_s);
}

using SecretResult = ExtensionSecrets::Result;
using SecretOperation = ExtensionSecrets::Operation;

const QByteArray probeScope(32, 'p');
const QByteArray probeFirst(64, '1'), probeSecond(64, '2'), probeInterrupted(64, '3');

auto openProbe(const QString &root, bool create = false)
{
    const auto input = ExtensionSecrets::passphrase(passphrase);
    return ExtensionSecretVault::open(root, probeScope, create, input->bytes, [] { return true; });
}

const auto officialId = ScrobbleDestinationConfig::listenBrainzId();
const auto lastFmId = ScrobbleDestinationConfig::lastFmId();
const auto alphaToken = u"synthetic-scrobble-alpha"_s;
const auto betaToken = u"synthetic-scrobble-beta"_s;
const auto lastFmToken = u"synthetic-scrobble-lastfm"_s;
const auto officialToken = u"synthetic-scrobble-official"_s;
const auto keyringToken = u"synthetic-scrobble-keyring"_s;
const auto rotatedToken = u"synthetic-scrobble-alpha-rotated"_s;

QString proxyEndpoint(const QString &prefix)
{
    return u"http://127.0.0.1:"_s + qEnvironmentVariable("MUZAITEN_SCROBBLE_PROXY") + prefix + u"/1"_s;
}

bool configureLoopbackTransport()
{
    bool ok = false;
    const auto port = qEnvironmentVariableIntValue("MUZAITEN_SCROBBLE_PROXY", &ok);
    const auto certs = QSslCertificate::fromPath(qEnvironmentVariable("MUZAITEN_SCROBBLE_CERT"));
    if (!ok || port <= 0 || port > 65535 || certs.size() != 1) return false;
    auto tls = QSslConfiguration::defaultConfiguration();
    tls.setCaCertificates(certs);
    QSslConfiguration::setDefaultConfiguration(tls);
    QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, u"127.0.0.1"_s,
                                                    static_cast<quint16>(port)));
    return true;
}

int witnessed(const QString &path, const QString &credential, const QString &method = {}, const QString &query = {})
{
    QFile trace(qEnvironmentVariable("MUZAITEN_SCROBBLE_WITNESS"));
    if (!trace.open(QIODevice::ReadOnly)) return 0;
    int result = 0;
    while (!trace.atEnd()) {
        const auto row = QJsonDocument::fromJson(trace.readLine()).object();
        if (row.value(u"path"_s).toString() == path && row.value(u"credential"_s).toString() == credential
            && row.value(u"method"_s).toString() == method && row.value(u"query"_s).toString().contains(query)) ++result;
    }
    return result;
}

QAction *menuAction(QWidget &window, const QString &text)
{
    for (auto *action : window.findChildren<QAction *>())
        if (action->text() == text) return action;
    return nullptr;
}

using DialogCheck = std::function<void(QDialog &)>;
void driveDialog(QObject &owner, const std::function<void()> &open, const DialogCheck &drive)
{
    bool exercised = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, &owner, [&] {
        QPointer<QDialog> widget(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
        if (!widget) return;
        const auto close = qScopeGuard([widget] { if (widget && widget->isVisible()) widget->reject(); });
        exercised = true;
        drive(*widget);
    });
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, &owner, [] {
        QTest::qFail("An unexpected modal dialog blocked the native action", __FILE__, __LINE__);
        if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget())) {
            qInfo("Blocked modal type: %s", modal->metaObject()->className());
            modal->reject();
        }
    });
    watchdog.start(14000);
    timer.start(0);
    open();
    QVERIFY(exercised);
}

void driveCredentials(QWidget &window, const QString &id, const DialogCheck &drive)
{
    auto *manage = menuAction(window, u"Manage scrobblers…"_s);
    QVERIFY(manage);
    driveDialog(window, [manage] { manage->trigger(); }, [id, &drive](QDialog &panel) {
        auto *credentials = panel.findChild<QPushButton *>(id + u".credentials"_s);
        QVERIFY(credentials);
        driveDialog(panel, [credentials] { credentials->click(); }, [&drive](QDialog &dialog) {
            QCOMPARE(dialog.objectName(), u"scrobbleCredentialsDialog"_s);
            drive(dialog);
        });
    });
}

void chooseHostStorage(QDialog &dialog, ExtensionSecretBackend backend)
{
    auto *choice = dialog.findChild<QComboBox *>(u"scrobbleStorageChoice"_s);
    QVERIFY(choice);
    const auto index = choice->findData(static_cast<int>(backend));
    QVERIFY(index >= 0);
    choice->setCurrentIndex(index);
}

void pressHost(QDialog &dialog, const QString &name)
{
    auto *button = dialog.findChild<QPushButton *>(name);
    QVERIFY(button);
    QTRY_VERIFY_WITH_TIMEOUT(button->isEnabled(), 10000);
    button->click();
}

void checkHost(QDialog &dialog, const QString &name, const QString &text)
{
    auto *label = dialog.findChild<QLabel *>(name);
    QVERIFY(label);
    QTRY_VERIFY2_WITH_TIMEOUT(label->text().contains(text), qPrintable(label->text()), 10000);
}

void hostVault(QDialog &dialog, bool create, const QString &input)
{
    driveDialog(dialog, [&dialog, create] {
        pressHost(dialog, create ? u"scrobbleVaultCreate"_s : u"scrobbleVaultUnlock"_s);
    }, [input, create](QDialog &prompt) {
        QCOMPARE(prompt.objectName(), u"scrobbleVaultPrompt"_s);
        auto *phrase = prompt.findChild<QLineEdit *>(u"scrobbleVaultPassphrase"_s);
        QVERIFY(phrase);
        QCOMPARE(phrase->echoMode(), QLineEdit::Password);
        phrase->setText(input);
        if (create) {
            auto *repeated = prompt.findChild<QLineEdit *>(u"scrobbleVaultConfirm"_s);
            QVERIFY(repeated);
            repeated->setText(input);
        }
        pressHost(prompt, u"scrobbleVaultApply"_s);
    });
}

void enterHostToken(QDialog &dialog, const QString &input)
{
    auto *token = dialog.findChild<QLineEdit *>(u"scrobbleNewToken"_s);
    QVERIFY(token);
    QVERIFY(token->text().isEmpty());
    QCOMPARE(token->echoMode(), QLineEdit::Password);
    QTRY_VERIFY(token->isEnabled());
    token->setText(input);
    pressHost(dialog, u"scrobbleStore"_s);
    QVERIFY(token->text().isEmpty());
    checkHost(dialog, u"scrobbleCredentialResult"_s, u"Token saved."_s);
}

void adoptHost(QDialog &dialog)
{
    chooseHostStorage(dialog, ExtensionSecretBackend::Passphrase);
    pressHost(dialog, u"scrobbleAdopt"_s);
    checkHost(dialog, u"scrobbleCredentialResult"_s, u"Private copy verified."_s);
    checkHost(dialog, u"scrobbleLegacyStatus"_s, u"retained and inactive"_s);
}

Track owedTrack()
{
    Track track;
    track.path = u"/synthetic/owed.flac"_s;
    track.title = u"Synthetic listen"_s;
    track.artistName = u"Synthetic artist"_s;
    track.durationMs = 180000;
    return track;
}

void setOffline(AppCore &core, bool offline)
{
    core.database()->setSetting(u"scrobble.offline"_s, offline ? u"true"_s : u"false"_s);
    core.reconfigureScrobblers();
}

ScrobbleSessions::Status hostStatus(AppCore &core, const QString &id)
{
    const auto observed = std::make_shared<std::optional<ScrobbleSessions::Status>>();
    core.scrobbleCredentialStatus(id, [observed](auto status) { *observed = status; });
    const bool completed = QTest::qWaitFor([observed] { return observed->has_value(); }, 10000);
    if (!completed) QTest::qFail("The native credential status did not return", __FILE__, __LINE__);
    return observed->value_or(ScrobbleSessions::Status{});
}

SecretResult coreAdopt(AppCore &core, const QString &id, ExtensionSecretBackend backend)
{
    const auto observed = std::make_shared<std::optional<SecretResult>>();
    core.adoptScrobbleCredential(id, backend, [observed](auto result) { *observed = result; });
    const bool completed = QTest::qWaitFor([observed] { return observed->has_value(); }, 10000);
    if (!completed) QTest::qFail("The native credential copy did not return", __FILE__, __LINE__);
    return observed->value_or(SecretResult::Unavailable);
}

void confirmHostRemoval(QDialog &manager, const QString &id)
{
    auto *remove = manager.findChild<QPushButton *>(id + u".remove"_s);
    QVERIFY(remove);
    QTRY_VERIFY(remove->isEnabled());
    driveDialog(manager, [remove] { remove->click(); }, [](QDialog &confirm) {
        auto *message = qobject_cast<QMessageBox *>(&confirm);
        QVERIFY(message);
        message->button(QMessageBox::Yes)->click();
    });
}

void closeManager(QDialog &dialog)
{
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    QVERIFY(buttons);
    auto *close = buttons->button(QDialogButtonBox::Close);
    QVERIFY(close && close->isEnabled());
    QTest::mouseClick(close, Qt::LeftButton);
    QVERIFY(!dialog.isVisible());
    QCOMPARE(dialog.result(), int(QDialog::Accepted));
}

void touchMarker(const QDir &gate, const QString &name)
{
    QFile file(gate.filePath(name));
    QVERIFY(file.open(QIODevice::WriteOnly));
}

void verifyHostSlot(const QString &id, SecretResult expected, QByteArrayView value = {})
{
    const auto paths = ExtensionHost::defaultPaths(StoreGeneration::select().profile());
    const auto statePath = QFileInfo(paths.outboxPath).absolutePath();
    ExtensionSecrets probe({paths.profileRoot, paths.configRoot, statePath, paths.dataRoot},
        statePath, ExtensionSecretBackend::Keyring);
    const auto observed = std::make_shared<std::optional<std::pair<SecretResult, bool>>>();
    probe.requestScrobbler(ExtensionSecretBackend::Keyring, id, u"initial"_s, ExtensionSecrets::HostOperation::Get,
        {}, [] { return true; }, [observed, expectedValue = value.toByteArray()](auto result, QByteArrayView payload) {
            observed->emplace(result, payload == expectedValue);
        });
    QTRY_VERIFY(observed->has_value());
    QCOMPARE(observed->value().first, expected);
    QVERIFY(observed->value().second);
}

QList<qint64> pendingIds(const ListenHistoryStore &history, const QString &id)
{
    QList<qint64> ids;
    for (const auto &listen : history.unsent(id, 20)) ids.append(listen.id);
    return ids;
}

}

class ExtensionSecretsTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto address = qEnvironmentVariable("MUZAITEN_SECRETS_TEST_BUS");
        QVERIFY2(!address.isEmpty() && address == qEnvironmentVariable("DBUS_SESSION_BUS_ADDRESS").section(u',', 0, 0)
                     && !qEnvironmentVariableIsEmpty("MUZAITEN_STATE_ROOT")
                     && !qEnvironmentVariableIsEmpty("MUZAITEN_SECRETS_FIXTURE"),
                 "Run this test via run_extension_secrets.py");
    }

    // Caller claim: the owned panel shows the legacy disposition and allows
    // a verified vault copy. A close or failed transfer keeps the legacy route.
    void hostVaultWrite()
    {
        QVERIFY(configureLoopbackTransport());
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        setOffline(core, true);
        auto destinations = core.scrobbleDestinations();
        const auto alpha = destinations.addCustom(u"Same name"_s, proxyEndpoint(u"/alpha"_s), true);
        const auto beta = destinations.addCustom(u"Same name"_s, proxyEndpoint(u"/fail"_s), true);
        destinations.setEnabled(lastFmId, true);
        core.setScrobbleDestinations(destinations);
        core.database()->setSetting(ScrobbleSessions::legacyKey(alpha), alphaToken);
        core.database()->setSetting(ScrobbleSessions::legacyKey(lastFmId), lastFmToken);
        core.database()->setSetting(ScrobbleSessions::legacyKey(officialId), officialToken);
        core.database()->setSetting(u"lastfm.apiKey"_s, u"synthetic-app-key"_s);
        core.database()->setSetting(u"lastfm.sharedSecret"_s, u"synthetic-app-secret"_s);
        QVERIFY(core.listenHistory()->recordListen(owedTrack(), QDateTime::currentSecsSinceEpoch() - 99, {alpha, beta, lastFmId}) > 0);
        QVERIFY(core.listenHistory()->setMetaValue(u"backfill.listenbrainz.account"_s, u"official"_s));
        core.listenHistory()->setMetaValue(ScrobbleBackfill::OldestTsMetaKey, u"1700000000"_s);
        core.listenHistory()->setMetaValue(ScrobbleBackfill::CanceledMetaKey, u"1"_s);
        auto window = runtime.makeWindow();
        QVERIFY(window);
        driveCredentials(*window, alpha, [](QDialog &dialog) {
            checkHost(dialog, u"scrobbleLegacyStatus"_s, u"legacy settings copy is present"_s);
        });
        QVERIFY(hostStatus(core, alpha).legacyActive);
        driveCredentials(*window, alpha, [](QDialog &dialog) {
            pressHost(dialog, u"scrobbleAdopt"_s);
            checkHost(dialog, u"scrobbleCredentialResult"_s, u"unavailable"_s);
            chooseHostStorage(dialog, ExtensionSecretBackend::Passphrase);
            pressHost(dialog, u"scrobbleAdopt"_s);
            checkHost(dialog, u"scrobbleCredentialResult"_s, u"locked"_s);
            hostVault(dialog, true, passphrase);
            checkHost(dialog, u"scrobbleVaultStatus"_s, u"Vault unlocked"_s);
            adoptHost(dialog);
        });
        driveCredentials(*window, officialId, adoptHost);
        driveCredentials(*window, lastFmId, adoptHost);
        driveCredentials(*window, beta, [](QDialog &dialog) {
            chooseHostStorage(dialog, ExtensionSecretBackend::SessionMemory);
            enterHostToken(dialog, betaToken);
        });
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(alpha)) == alphaToken);
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(beta)).isEmpty());
        QCOMPARE(core.listenHistory()->pendingCount(alpha), 1);
        QCOMPARE(core.listenHistory()->pendingCount(beta), 1);
        QCOMPARE(witnessed(u"/alpha/1/submit-listens"_s, u"alpha"_s), 0);
    }

    // Caller claim: restart, lock and account changes preserve the owed rows
    // and send the next authenticated requests with the selected credentials.
    void hostVaultReopen()
    {
        QVERIFY(configureLoopbackTransport());
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        const auto destinations = core.scrobbleDestinations();
        QCOMPARE(destinations.items.size(), 4);
        const auto alpha = destinations.items.at(2).id;
        const auto beta = destinations.items.at(3).id;
        auto *history = core.listenHistory();
        const auto owed = history->unsent(alpha, 5);
        QCOMPARE(owed.size(), 1);
        QCOMPARE(history->pendingCount(beta), 1);
        QCOMPARE(hostStatus(core, alpha).result, SecretResult::Locked);
        QCOMPARE(hostStatus(core, beta).result, SecretResult::Missing);
        QCOMPARE(core.startBackfill(officialId), u"credential-storage-unavailable"_s);
        QCOMPARE(history->metaValue(ScrobbleBackfill::OldestTsMetaKey), u"1700000000"_s);
        QCOMPARE(history->metaValue(ScrobbleBackfill::CanceledMetaKey), u"1"_s);
        setOffline(core, false);
        QCOMPARE(history->pendingCount(alpha), 1);
        QCOMPARE(history->pendingCount(lastFmId), 1);
        QCOMPARE(witnessed(u"/alpha/1/submit-listens"_s, u"alpha"_s), 0);

        auto window = runtime.makeWindow();
        QVERIFY(window);
        driveCredentials(*window, alpha, [](QDialog &dialog) {
            hostVault(dialog, false, u"wrong test passphrase"_s);
            checkHost(dialog, u"scrobbleVaultStatus"_s, u"rejected"_s);
            hostVault(dialog, false, passphrase);
            checkHost(dialog, u"scrobbleVaultStatus"_s, u"Vault unlocked"_s);
        });
        QVERIFY(core.extensionHost()->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        QCOMPARE(hostStatus(core, alpha).result, SecretResult::Ok);
        QCOMPARE(history->metaValue(ScrobbleBackfill::CanceledMetaKey), u"1"_s);
        QCOMPARE(witnessed(u"/1/validate-token"_s, u"official"_s), 0);
        QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(alpha), 0, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(lastFmId), 0, 10000);
        QCOMPARE(history->unsent(beta, 5).first().id, owed.first().id);
        QCOMPARE(witnessed(u"/alpha/1/submit-listens"_s, u"alpha"_s), 1);
        QCOMPARE(witnessed(u"/2.0/"_s, u"lastfm"_s, u"track.scrobble"_s), 1);
        QCOMPARE(witnessed(u"/fail/1/submit-listens"_s, u"beta"_s), 0);

        auto *backfill = menuAction(*window, u"Import ListenBrainz history"_s);
        QVERIFY(backfill);
        backfill->trigger();
        QTRY_COMPARE_WITH_TIMEOUT(witnessed(u"/1/user/official/listens"_s, u"official"_s, {}, u"max_ts=1700000000"_s), 1, 10000);
        QTRY_VERIFY(!core.backfillStatus().running);

        driveCredentials(*window, alpha, [](QDialog &dialog) { enterHostToken(dialog, rotatedToken); });
        const auto paths = ExtensionHost::defaultPaths(StoreGeneration::select().profile());
        const auto statePath = QFileInfo(paths.outboxPath).absolutePath();
        ExtensionSecrets retiredSlotProbe({paths.profileRoot, paths.configRoot, statePath, paths.dataRoot},
            statePath, ExtensionSecretBackend::Passphrase);
        retiredSlotProbe.openVault(false, ExtensionSecrets::passphrase(passphrase));
        QTRY_VERIFY(retiredSlotProbe.vaultState().unlocked);
        const auto retired = std::make_shared<std::optional<SecretResult>>();
        retiredSlotProbe.requestScrobbler(ExtensionSecretBackend::Passphrase, alpha, u"initial"_s,
            ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
            [retired](auto result, QByteArrayView) { *retired = result; });
        QTRY_VERIFY(retired->has_value());
        QCOMPARE(**retired, SecretResult::Missing);
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(alpha)) == alphaToken);
        driveCredentials(*window, beta, [](QDialog &dialog) { enterHostToken(dialog, betaToken); });
        QTRY_COMPARE_WITH_TIMEOUT(witnessed(u"/fail/1/submit-listens"_s, u"beta"_s), 1, 10000);
        QCOMPARE(history->pendingCount(beta), 1);

        auto *manage = menuAction(*window, u"Manage scrobblers…"_s);
        QVERIFY(manage);
        const auto holding = QFileInfo(qEnvironmentVariable("MUZAITEN_SCROBBLE_WITNESS")).dir();
        auto moved = core.scrobbleDestinations();
        for (auto &destination : moved.items)
            if (destination.id == alpha) destination.apiRoot = proxyEndpoint(u"/hold"_s);
        core.setScrobbleDestinations(moved);
        QVERIFY(runtime.drain());
        driveDialog(*window, [manage] { manage->trigger(); }, [&core, &holding, alpha](QDialog &dialog) {
            pressHost(dialog, alpha + u".test"_s);
            QTRY_VERIFY(holding.exists(u"scrobble-holding"_s));
            auto *url = dialog.findChild<QLineEdit *>(alpha + u".url"_s);
            QVERIFY(url);
            url->setText(proxyEndpoint(u"/moved"_s));
            emit url->editingFinished();
            QFile release(holding.filePath(u"scrobble-release"_s));
            QVERIFY(release.open(QIODevice::WriteOnly));
            release.close();
            pressHost(dialog, alpha + u".test"_s);
            checkHost(dialog, alpha + u".status"_s, u"Connected as rotated"_s);
            QCOMPARE(witnessed(u"/hold/1/validate-token"_s, u"rotated"_s), 1);
            QCOMPARE(witnessed(u"/moved/1/validate-token"_s, u"rotated"_s), 1);
            QCOMPARE(core.scrobbleDestinations().find(alpha)->apiRoot, proxyEndpoint(u"/moved"_s));
        });

        driveCredentials(*window, alpha, [](QDialog &dialog) {
            auto *disconnect = dialog.findChild<QPushButton *>(u"scrobbleDisconnect"_s);
            QVERIFY(disconnect);
            QTRY_VERIFY(disconnect->isEnabled());
            driveDialog(dialog, [disconnect] { disconnect->click(); }, [](QDialog &confirm) {
                auto *message = qobject_cast<QMessageBox *>(&confirm);
                QVERIFY(message);
                message->button(QMessageBox::Yes)->click();
            });
            checkHost(dialog, u"scrobbleCredentialResult"_s, u"Disconnected."_s);
        });
        QCOMPARE(hostStatus(core, alpha).result, SecretResult::Missing);
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(alpha)).isEmpty());
        QCOMPARE(history->pendingCount(beta), 1);

        auto *lastFm = menuAction(*window, u"Last.fm API settings…"_s);
        QVERIFY(lastFm);
        QDesktopServices::setUrlHandler(u"https"_s, this, "fakeBrowser");
        const auto browser = qScopeGuard([] { QDesktopServices::unsetUrlHandler(u"https"_s); });
        driveDialog(*window, [lastFm] { lastFm->trigger(); }, [this](QDialog &dialog) {
            pressHost(dialog, u"lastfm.rotate"_s);
            checkHost(dialog, u"lastfm.accountStatus"_s, u"Connected as fixture"_s);
            QCOMPARE(m_browserRequests, 1);
        });
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(lastFmId)) == lastFmToken);
        QVERIFY(history->recordListen(owedTrack(), QDateTime::currentSecsSinceEpoch() - 98, {lastFmId}) > 0);
        QMetaObject::invokeMethod(core.lastFmScrobbler(), "uploadBacklog", Qt::QueuedConnection);
        QTRY_COMPARE_WITH_TIMEOUT(witnessed(u"/2.0/"_s, u"lastfm-fresh"_s, u"track.scrobble"_s), 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(lastFmId), 0, 10000);
        qInfo("Last.fm protected rotation delivered a real owed row through the loopback fixture");
        driveDialog(*window, [lastFm] { lastFm->trigger(); }, [](QDialog &dialog) {
            checkHost(dialog, u"lastfm.accountStatus"_s, u"Connected as fixture"_s);
            pressHost(dialog, u"lastfm.accountAction"_s);
            pressHost(dialog, u"lastfm.accountAction"_s);
            checkHost(dialog, u"lastfm.accountStatus"_s, u"No credential"_s);
        });
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(lastFmId)).isEmpty());
        qInfo("Last.fm logout removed both credential routes");
        driveDialog(*window, [lastFm] { lastFm->trigger(); }, [this](QDialog &dialog) {
            chooseHostStorage(dialog, ExtensionSecretBackend::Passphrase);
            pressHost(dialog, u"lastfm.accountAction"_s);
            checkHost(dialog, u"lastfm.accountStatus"_s, u"Connected as fixture"_s);
            QCOMPARE(m_browserRequests, 2);
        });

        auto duplicate = core.scrobbleDestinations();
        const auto newId = duplicate.addCustom(u"Same name"_s, proxyEndpoint(u"/fail"_s), true);
        core.setScrobbleDestinations(duplicate);
        QVERIFY(newId != alpha && newId != beta);
        QCOMPARE(hostStatus(core, newId).result, SecretResult::Missing);
        QCOMPARE(history->pendingCount(newId), 0);
        QCOMPARE(history->unsent(beta, 5).first().id, owed.first().id);
    }

    void hostKeyringWrite()
    {
        QVERIFY(configureLoopbackTransport());
        Fixture f;
        QVERIFY(f.start());
        auto &core = f.runtime.core();
        setOffline(core, true);
        auto destinations = core.scrobbleDestinations();
        const auto id = destinations.addCustom(u"Fixture keyring"_s, proxyEndpoint(u"/keyring"_s), true);
        QVERIFY(f.add(first, u"1"_s, id));
        core.setScrobbleDestinations(destinations);
        core.database()->setSetting(ScrobbleSessions::legacyKey(id), keyringToken);
        const auto refused = qEnvironmentVariableIsSet("MUZAITEN_TEST_UNCERTAIN_KEYRING_WRITE")
            ? SecretResult::Unavailable : SecretResult::Denied;
        QCOMPARE(coreAdopt(core, id, ExtensionSecretBackend::Keyring), refused);
        QVERIFY(hostStatus(core, id).legacyActive);
        QVERIFY(core.listenHistory()->recordListen(owedTrack(), QDateTime::currentSecsSinceEpoch() - 97, {id}) > 0);
        QCOMPARE(core.listenHistory()->pendingCount(id), 1);
        QSignalSpy probe(core.listenBrainzHub(), &ListenBrainzHub::tokenValidated);
        core.testScrobbleCredential(id, 1, proxyEndpoint(u"/keyring"_s));
        QTRY_COMPARE(probe.size(), 1);
        QCOMPARE(probe.first().at(2).value<ScrobbleTestResult>().userName, u"keyring"_s);
        QCOMPARE(core.listenHistory()->pendingCount(id), 1);
    }

    void hostKeyringRetry()
    {
        QVERIFY(configureLoopbackTransport());
        Fixture f;
        QVERIFY(f.start());
        auto &core = f.runtime.core();
        const auto id = core.scrobbleDestinations().items.at(2).id;
        QVERIFY(hostStatus(core, id).legacyActive);
        core.database()->setSetting(ScrobbleSessions::legacyKey(id), u"changed legacy fixture"_s);
        QCOMPARE(coreAdopt(core, id, ExtensionSecretBackend::Keyring), SecretResult::Conflict);
        QVERIFY(hostStatus(core, id).legacyActive);
        core.database()->setSetting(ScrobbleSessions::legacyKey(id), keyringToken);
        QCOMPARE(coreAdopt(core, id, ExtensionSecretBackend::Keyring), SecretResult::Ok);
        QVERIFY(!hostStatus(core, id).legacyActive);
        QVERIFY(core.database()->setting(ScrobbleSessions::legacyKey(id)) == keyringToken);
        QCOMPARE(witnessed(u"/keyring/1/submit-listens"_s, u"keyring"_s),
                 qEnvironmentVariableIntValue("MUZAITEN_KEYRING_BASELINE_REQUESTS"));
    }

    void hostKeyringReopen()
    {
        QVERIFY(configureLoopbackTransport());
        Fixture f;
        QVERIFY(f.start());
        auto &core = f.runtime.core();
        const auto id = core.scrobbleDestinations().items.at(2).id;
        QCOMPARE(hostStatus(core, id).result, SecretResult::Ok);
        QVERIFY(f.host()->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        QCOMPARE(hostStatus(core, id).result, SecretResult::Ok);
        QVERIFY(f.host()->selectSecretBackend(ExtensionSecretBackend::Keyring));
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(!f.connection().ref.id.isEmpty());
        QCOMPARE(f.call(u"get"_s, {}, first, id), u"secret_missing"_s);
        const auto authority = hostStatus(core, id);
        QVERIFY(authority.backend == ExtensionSecretBackend::Keyring);
        QVERIFY(authority.legacy && !authority.legacyActive);
        setOffline(core, false);
        QTRY_COMPARE_WITH_TIMEOUT(core.listenHistory()->pendingCount(id), 0, 10000);
        QCOMPARE(witnessed(u"/keyring/1/submit-listens"_s, u"keyring"_s), 1);
    }

    // Confirming removal owns the permanent ID beyond the manager's lifetime.
    void hostRemovalSurvivesClose()
    {
        const QDir gate(qEnvironmentVariable("MUZAITEN_TEST_KEYRING_DELETE_GATE"));
        QVERIFY(gate.isAbsolute());
        auto runtime = std::make_unique<NavigationFixture>([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime->start());
        auto &core = runtime->core();
        setOffline(core, true);
        auto destinations = core.scrobbleDestinations();
        const auto target = destinations.addCustom(u"Duplicate server"_s, u"https://fixture.invalid/1"_s, true);
        const auto survivor = destinations.addCustom(u"Duplicate server"_s, u"https://fixture.invalid/1"_s, true);
        const auto disconnected = destinations.addCustom(u"Disconnect only"_s, u"https://other.invalid/1"_s, true);
        core.setScrobbleDestinations(destinations);
        for (const auto &id : {target, survivor, disconnected}) {
            core.database()->setSetting(ScrobbleSessions::legacyKey(id), keyringToken);
            QCOMPARE(coreAdopt(core, id, ExtensionSecretBackend::Keyring), SecretResult::Ok);
        }
        auto *history = core.listenHistory();
        const auto targetPending = history->recordListen(owedTrack(), 1700000010, {target});
        const auto sharedPending = history->recordListen(owedTrack(), 1700000020, {target, survivor});
        const auto acknowledged = history->recordListen(owedTrack(), 1700000030, {target, survivor});
        const auto keepPending = history->recordListen(owedTrack(), 1700000040, {disconnected});
        QVERIFY(targetPending > 0 && sharedPending > 0 && acknowledged > 0 && keepPending > 0);
        history->markSent(target, {acknowledged});
        history->markSent(survivor, {acknowledged});
        auto window = runtime->makeWindow();
        QVERIFY(window);
        auto *manage = menuAction(*window, u"Manage scrobblers…"_s);
        QVERIFY(manage);

        touchMarker(gate, u"arm"_s);
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            confirmHostRemoval(dialog, target);
            QTRY_VERIFY(gate.exists(u"held"_s));
            closeManager(dialog);
        });
        QVERIFY(gate.exists(u"held"_s));
        QVERIFY(!gate.exists(u"release"_s));
        QVERIFY(core.scrobbleDestinations().find(target));
        QCOMPARE(pendingIds(*history, target), (QList<qint64>{targetPending, sharedPending}));
        // An application-side edit to the matching server must survive the
        // completion of the operation accepted by the original manager.
        auto edited = core.scrobbleDestinations();
        QVERIFY(edited.setEnabled(survivor, false));
        core.setScrobbleDestinations(edited);
        touchMarker(gate, u"release"_s);
        QTRY_VERIFY(core.database()->setting(ScrobbleSessions::legacyKey(target)).isEmpty());
        verifyHostSlot(target, SecretResult::Missing);
        qInfo("Confirmed through Close while delete was held; protected slot and retained legacy row are gone");
        const bool removed = QTest::qWaitFor([&] { return !core.scrobbleDestinations().find(target); }, 2500);
        if (!removed)
            qInfo("After credential deletion: configured row present, target pending %d, survivor pending %d",
                  history->pendingCount(target), history->pendingCount(survivor));
        QVERIFY2(removed, "The accepted removal must finish after the manager closes");
        QVERIFY(pendingIds(*history, target).isEmpty());
        QCOMPARE(history->sentCount(target), 0);
        QCOMPARE(pendingIds(*history, survivor), QList<qint64>{sharedPending});
        QCOMPARE(history->sentCount(survivor), 1);
        QCOMPARE(history->totalCount(), 4);
        const auto retained = core.scrobbleDestinations();
        QCOMPARE(*retained.find(survivor), *edited.find(survivor));
        verifyHostSlot(survivor, SecretResult::Ok, keyringToken.toUtf8());
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            QVERIFY(!dialog.findChild<QPushButton *>(target + u".remove"_s));
            QVERIFY(dialog.findChild<QPushButton *>(survivor + u".remove"_s));
        });

        QVERIFY(QFile::remove(gate.filePath(u"held"_s)));
        QVERIFY(QFile::remove(gate.filePath(u"release"_s)));
        touchMarker(gate, u"refuse"_s);
        touchMarker(gate, u"arm"_s);
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            confirmHostRemoval(dialog, survivor);
            QTRY_VERIFY(gate.exists(u"held"_s));
            closeManager(dialog);
        });
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            checkHost(dialog, survivor + u".status"_s, u"Removing…"_s);
            touchMarker(gate, u"release"_s);
            checkHost(dialog, survivor + u".status"_s, u"Removal incomplete"_s);
        });
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            checkHost(dialog, survivor + u".status"_s, u"Removal incomplete"_s);
            const auto *label = dialog.findChild<QLabel *>(survivor + u".status"_s);
            QVERIFY(label && label->toolTip().contains(u"Storage access was denied"_s));
            auto *remove = dialog.findChild<QPushButton *>(survivor + u".remove"_s);
            QVERIFY(remove);
            QTRY_VERIFY(remove->isEnabled());
        });
        QCOMPARE(pendingIds(*history, survivor), QList<qint64>{sharedPending});
        verifyHostSlot(survivor, SecretResult::Ok, keyringToken.toUtf8());
        QVERIFY(!core.database()->setting(ScrobbleSessions::legacyKey(survivor)).isEmpty());
        qInfo("Reopened manager reported refused removal and retained both credential copies and the pending row");

        driveCredentials(*window, disconnected, [](QDialog &dialog) {
            auto *disconnect = dialog.findChild<QPushButton *>(u"scrobbleDisconnect"_s);
            QVERIFY(disconnect);
            QTRY_VERIFY(disconnect->isEnabled());
            driveDialog(dialog, [disconnect] { disconnect->click(); }, [](QDialog &confirm) {
                auto *message = qobject_cast<QMessageBox *>(&confirm);
                QVERIFY(message);
                message->button(QMessageBox::Yes)->click();
            });
            checkHost(dialog, u"scrobbleCredentialResult"_s, u"Disconnected."_s);
        });
        QCOMPARE(pendingIds(*history, disconnected), QList<qint64>{keepPending});
        verifyHostSlot(disconnected, SecretResult::Missing);
        window.reset();
        QVERIFY(runtime->shutdown());
        runtime.reset();

        NavigationFixture restarted([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(restarted.start());
        auto &restored = restarted.core();
        const auto saved = restored.scrobbleDestinations();
        QVERIFY(!saved.find(target));
        QVERIFY(saved.find(survivor) && saved.find(disconnected));
        QCOMPARE(*saved.find(survivor), *edited.find(survivor));
        QVERIFY(restored.database()->setting(ScrobbleSessions::legacyKey(target)).isEmpty());
        QVERIFY(restored.database()->setting(ScrobbleSessions::legacyKey(disconnected)).isEmpty());
        QCOMPARE(hostStatus(restored, survivor).result, SecretResult::Ok);
        QCOMPARE(hostStatus(restored, disconnected).result, SecretResult::Missing);
        verifyHostSlot(target, SecretResult::Missing);
        verifyHostSlot(survivor, SecretResult::Ok, keyringToken.toUtf8());
        verifyHostSlot(disconnected, SecretResult::Missing);
        const auto &persisted = *restored.listenHistory();
        QVERIFY(pendingIds(persisted, target).isEmpty());
        QCOMPARE(persisted.sentCount(target), 0);
        QCOMPARE(pendingIds(persisted, survivor), QList<qint64>{sharedPending});
        QCOMPARE(persisted.sentCount(survivor), 1);
        QCOMPARE(pendingIds(persisted, disconnected), QList<qint64>{keepPending});
        QCOMPARE(persisted.totalCount(), 4);
        qInfo() << "Restart pending IDs: removed" << pendingIds(persisted, target)
                << "matching survivor" << pendingIds(persisted, survivor)
                << "disconnected" << pendingIds(persisted, disconnected);
    }

    // A history submission accepted before confirmation cannot insert a
    // delivery row after the destination has been removed.
    void hostRemovalWaitsForAcceptedHistory()
    {
        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        setOffline(core, true);
        auto destinations = core.scrobbleDestinations();
        const auto target = destinations.addCustom(u"Queued edit"_s, u"https://fixture.invalid/1"_s, false);
        core.setScrobbleDestinations(destinations);
        const auto listen = core.listenHistory()->recordListen(owedTrack(), 1700000010, {officialId});
        QVERIFY(listen > 0);

        const auto entered = std::make_shared<QSemaphore>();
        const auto release = std::make_shared<QSemaphore>();
        auto unblock = qScopeGuard([release] { release->release(); });
        const auto queued = std::make_shared<std::optional<bool>>();
        runtime.writer()->write(runtime.client(), 0, LibraryWriter::Store::History,
            [entered, release, target, listen](LibraryWriter::Stores &stores, QString &) {
                entered->release();
                return release->tryAcquire(1, 10000) && stores.history.markOwed(target, {listen}) == 1;
            },
            [queued](Async::Result<bool> result) { queued->emplace(result.ok()); });
        QTRY_VERIFY(entered->available() == 1);

        auto window = runtime.makeWindow();
        QVERIFY(window);
        auto *manage = menuAction(*window, u"Manage scrobblers…"_s);
        QVERIFY(manage);
        driveDialog(*window, [manage] { manage->trigger(); }, [&](QDialog &dialog) {
            confirmHostRemoval(dialog, target);
            closeManager(dialog);
        });
        const bool removedEarly = QTest::qWaitFor([&] { return !core.scrobbleDestinations().find(target); }, 1200);
        release->release();
        unblock.dismiss();
        QTRY_VERIFY(queued->has_value());
        QVERIFY(**queued);
        QTRY_VERIFY(!core.scrobbleDestinations().find(target));
        const auto pending = pendingIds(*core.listenHistory(), target);
        if (!pending.isEmpty()) qInfo() << "Removed destination reappeared in pending delivery IDs:" << pending;
        QVERIFY2(pending.isEmpty(), "Removal must discard previously accepted delivery writes");
        QVERIFY(!removedEarly);
        QCOMPARE(pendingIds(*core.listenHistory(), officialId), QList<qint64>{listen});
        qInfo("The accepted history write completed, then removal cleared only its target delivery");
    }

    void retiredCredentials()
    {
        Fixture fixture;
        QVERIFY(fixture.add(first));
        QVERIFY(fixture.add(second));
        QVERIFY(fixture.start());
        QVERIFY(fixture.host()->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        for (const auto &id : {first, second}) {
            QVERIFY(fixture.grant(id));
            QVERIFY(fixture.connectHelper(id));
            QTRY_VERIFY(fixture.connection(id).connected);
            for (const auto &name : {slot, u"other"_s})
                QCOMPARE(fixture.call(u"put"_s, u"first"_s, id, name), u"ok"_s);
        }
        const auto fingerprint = fixture.status(first).approvedFingerprint;
        const auto original = fixture.connection().ref;
        const auto readSlot = [&](const ExtensionConnectionRef &ref, const QString &name) {
            auto result = std::make_shared<std::optional<SecretResult>>();
            fixture.host()->nativeSecrets().request(first, fingerprint, ref.id, name, ExtensionSecrets::Operation::Get,
                {}, QDeadlineTimer(1000), [] { return true; }, [result](SecretResult observed, QByteArrayView) { *result = observed; });
            return QTest::qWaitFor([result] { return result->has_value(); }, 2000) ? **result : SecretResult::Unavailable;
        };
        QCOMPARE(readSlot(original, slot), SecretResult::Ok);
        QCOMPARE(fixture.run({{u"op"_s, u"replace"_s}}), u"opening"_s);
        QTRY_VERIFY(fixture.connection().connected && fixture.connection().ref.id != original.id);
        QTRY_COMPARE(readSlot(original, slot), SecretResult::Missing);
        QTRY_COMPARE(readSlot(original, u"other"_s), SecretResult::Missing);
        const auto replacement = fixture.connection().ref;
        QCOMPARE(fixture.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(readSlot(replacement, slot), SecretResult::Ok);
        QVERIFY(fixture.command(u"remove-connection"_s, first, replacement.toJson()));
        QTRY_VERIFY(fixture.connection().ref.id.isEmpty());
        QTRY_COMPARE(readSlot(replacement, slot), SecretResult::Missing);
        QTRY_COMPARE(fixture.status(first).cleanupPending, 0);
        QCOMPARE(fixture.call(u"get"_s, u"first"_s, second), u"ok"_s);
    }

    void startupCredentialCleanup()
    {
        Fixture fixture;
        QVERIFY(fixture.add(first));
        const auto paths = ExtensionHost::defaultPaths(AppPaths::resolveProfile());
        SettingsStore settings(fixture.root.filePath(u"settings.sqlite"_s));
        QVERIFY(settings.setSetting(u"extensions/secret-backend"_s, u"session-memory"_s));
        {
            ExtensionOutbox schema(paths.outboxPath);
            std::optional<bool> initialized;
            schema.initialize([&](bool ok, QString) { initialized = ok; });
            QTRY_VERIFY(initialized.has_value());
            QVERIFY(*initialized);
        }
        const QByteArray fp("old-fingerprint");
        const auto retired = u"retired-id"_s;
        const auto active = u"active-id"_s;
        const auto connectionName = u"legacy-secrets-seed"_s;
        {
            auto db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connectionName);
            db.setDatabaseName(paths.outboxPath);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(u"DROP TABLE connection_credentials"_s));
            QVERIFY(q.exec(u"ALTER TABLE connections DROP COLUMN legacy_credentials"_s));
            QVERIFY(q.exec(u"ALTER TABLE connections DROP COLUMN credential_fingerprint"_s));
            QVERIFY(q.exec(u"ALTER TABLE connections DROP COLUMN legacy_slot_names"_s));
            QVERIFY(q.exec(u"ALTER TABLE events DROP COLUMN hidden_ms"_s));
            QVERIFY(q.exec(u"ALTER TABLE events DROP COLUMN discarded_ms"_s));
            QVERIFY(q.exec(u"PRAGMA user_version=3"_s));
            for (const auto &id : {retired, active}) {
                q.prepare(u"INSERT INTO connections(id,extension_id,fingerprint,account_hash,generation,retired) VALUES(?,?,?,?,1,?)"_s);
                q.addBindValue(id);
                q.addBindValue(first);
                q.addBindValue(fp);
                q.addBindValue(QByteArray("account"));
                q.addBindValue(id == retired ? 1 : 0);
                QVERIFY(q.exec());
            }
        }
        QSqlDatabase::removeDatabase(connectionName);
        ExtensionHost::Timing timing;
        timing.credentialRetryMs = 80;
        ExtensionHost host(paths, settings, timing, nullptr, ExtensionHost::ApprovalStart::AfterRecovery);
        const auto access = [&](const QString &id, ExtensionSecrets::Operation op) {
            auto result = std::make_shared<std::optional<SecretResult>>();
            host.nativeSecrets().request(first, fp, id, slot, op,
                op == ExtensionSecrets::Operation::Put ? QByteArray("test") : QByteArray{}, QDeadlineTimer(1000),
                [] { return true; }, [result](SecretResult observed, QByteArrayView) { *result = observed; });
            return QTest::qWaitFor([result] { return result->has_value(); }, 2000) ? **result : SecretResult::Unavailable;
        };
        QCOMPARE(access(retired, ExtensionSecrets::Operation::Put), SecretResult::Ok);
        QCOMPARE(access(active, ExtensionSecrets::Operation::Put), SecretResult::Ok);
        host.beginApprovalChecks();
        QTRY_COMPARE(access(retired, ExtensionSecrets::Operation::Get), SecretResult::Missing);
        QCOMPARE(access(active, ExtensionSecrets::Operation::Get), SecretResult::Ok);
        // The private bus has no Secret Service. Its legacy candidates stay pending.
        QTRY_COMPARE(host.extensions().first().cleanupPending, 2);
        // The old fingerprint has no surviving manifest. Additional historical slot names are unknown.
        QCOMPARE(host.extensions().first().cleanupUnindexed, 1);
        QTRY_VERIFY(host.extensions().first().cleanupError.contains(u"keyring"_s));
        QVERIFY(host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
        FaultService service(u"cleanup-retry"_s);
        service.mode = FaultService::DeleteUnprompted;
        QVERIFY(service.start());
        QTRY_COMPARE(host.extensions().first().cleanupPending, 0);
        QTRY_VERIFY(host.extensions().first().cleanupError.isEmpty());
        QCOMPARE(service.deletes, 4);
        QCOMPARE(service.secretReadAttempts, 0);
        QCOMPARE(access(active, ExtensionSecrets::Operation::Get), SecretResult::Ok);
        QVERIFY(host.handleIpc(u"extensions-status"_s, {}).value(u"storage_ready"_s).toBool());
    }

    void fakeBrowser(const QUrl &) { ++m_browserRequests; }

    // Caller claim: only an approved registered slot in the live local binding
    // works, and same-slot operations observe helper request order.
    void writeDurable()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.add(second));
        QVERIFY(f.start());
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"unchecked"_s);
        QVERIFY(f.grant(first, false));
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"capability_denied"_s);

        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"unknown"_s), u"invalid_secret_request"_s);
        QCOMPARE(f.call(u"put"_s, u"oversize"_s), u"invalid_secret_request"_s);
        QCOMPARE(f.run({{u"op"_s, u"get"_s}, {u"extra"_s, QJsonObject{{u"collection"_s, u"foreign"_s}}}}),
                 u"invalid_secret_request"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.run({{u"op"_s, u"batch"_s}}), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_missing"_s);

        const auto original = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"reopen"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().ref.generation > original.generation);
        QCOMPARE(f.connection().ref.id, original.id);
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, original.toJson()}}), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);

        QVERIFY(f.grant(second));
        QVERIFY(f.connectHelper(second));
        QTRY_VERIFY(f.connection(second).connected);
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, f.connection().ref.toJson()}}, second), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s, second), u"ok"_s);
        const auto secondOld = f.connection(second).ref;
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}, second), u"opening"_s);
        QTRY_VERIFY(f.connection(second).ref.id != secondOld.id && f.connection(second).connected);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);
        const auto retired = f.connection(second).ref;
        QVERIFY(f.command(u"remove-connection"_s, second, retired.toJson()));
        QTRY_VERIFY(f.connection(second).ref.id.isEmpty());
        QCOMPARE(f.run({{u"op"_s, u"delete"_s}, {u"context"_s, retired.toJson()}}, second), u"stale_connection"_s);
        QVERIFY(f.connectHelper(second));
        QTRY_VERIFY(f.connection(second).connected);
        QVERIFY(f.connection(second).ref.id != retired.id);
        QCOMPARE(f.call(u"get"_s, {}, second), u"secret_missing"_s);

        QCOMPARE(f.call(u"put"_s, u"first"_s, second), u"ok"_s);
        const auto previousApproval = f.connection(second).ref;
        QVERIFY(f.add(second, u"2"_s));
        QVERIFY(!f.grant(second));
        QCOMPARE(f.connection(second).ref, previousApproval);
        QCOMPARE(f.call(u"get"_s, u"first"_s, second), u"ok"_s);

        const auto migratedConn = f.connection(second).ref;
        QVERIFY(f.add(second, u"3"_s));
        std::optional<bool> updateOk;
        f.host()->approveUpdate(second, {ExtensionSecrets::capability},
            [&updateOk](bool ok, QString) { updateOk = ok; });
        QTRY_VERIFY(updateOk.has_value());
        QVERIFY(*updateOk);
        QTRY_VERIFY(f.connection(second).connected && f.connection(second).ref.generation > migratedConn.generation);
        QCOMPARE(f.connection(second).ref.id, migratedConn.id);
        QCOMPARE(f.call(u"get"_s, u"first"_s, second), u"ok"_s);

        QVERIFY(lockDefaultCollection());
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"secret_locked"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_locked"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 1));
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"session-memory"_s);
        QVERIFY(!f.storage().value(u"persistent"_s).toBool());
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QVERIFY(f.host()->setEnabled(first, false));
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(f.runtime.shutdown());
    }

    // Separate app and daemon processes use the same private operational store.
    void reopenDurable()
    {
        Fixture f;
        QVERIFY(f.start());
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"session-memory"_s);
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"delete"_s), u"ok"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
    }

    // The clone carries identical connection IDs, approvals, manifest bytes and
    // executable paths. Only the private profile location differs.
    void clonedProfile()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"delete"_s), u"secret_missing"_s);
    }

    // A bus fixture holds specific calls so the test can cancel or replace
    // the binding before I/O completes. The helper and storage client are real.
    void keyringFaults()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        Track track;
        track.path = f.root.filePath(u"synthetic-track.flac"_s);
        track.title = u"Queued before storage failed"_s;
        f.runtime.client().player()->appendTracks({track});
        QTRY_COMPARE(f.runtime.client().player()->queue().size(), 1);
        f.retainWork();
        QCOMPARE(f.run({{u"op"_s, u"upstream"_s}}), u"reported"_s);

        QCOMPARE(f.call(u"put"_s, u"first"_s), u"storage_unavailable"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"unavailable"_s);
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"keyring"_s);
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);

        FaultService fixture(u"synthetic-keyring"_s);
        QVERIFY(fixture.start());
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"secret_denied"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"denied"_s);
        fixture.mode = FaultService::Locked;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(f.storage().value(u"state"_s).toString(), u"locked"_s);
        fixture.mode = FaultService::LockedDefault;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QCOMPARE(fixture.continuationCalls, 2);

        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        auto *label = manager.findChild<QLabel *>(u"extensionSecretStatus"_s);
        QVERIFY(label);
        QTRY_VERIFY(label->text().startsWith(u"The OS keyring is locked."_s));
        QCOMPARE(f.runtime.client().player()->queue().size(), 1);
        QCOMPARE(f.status().outboxBacklog, 1);
        QTRY_VERIFY(f.connection().work.pending == 5 && f.connection().work.unknown == 2);
        QVERIFY(std::ranges::any_of(f.status().readiness, [](const auto &status) {
            return status.reason == u"upstream_unavailable"_s;
        }));

        fixture.mode = FaultService::DeletePrompt;
        QCOMPARE(f.call(u"delete"_s), u"secret_denied"_s);
        QCOMPARE(fixture.deletes, 1);
        QTRY_COMPARE(fixture.dismissed, 1);
        QCOMPARE(fixture.continuationCalls, 2);

        fixture.mode = FaultService::HoldSearch;
        const auto cancelled = f.invoke({{u"op"_s, u"arm-cancel"_s}});
        QTRY_COMPARE(fixture.held.member(), u"SearchItems"_s);
        QCOMPARE(f.run({{u"op"_s, u"cancel"_s}}), u"cancelling"_s);
        QTRY_COMPARE(*cancelled, u"canceled"_s);
        fixture.mode = FaultService::Denied;
        QVERIFY(fixture.release(FaultService::matches(false, false)));
        QCOMPARE(f.call(u"get"_s), u"secret_denied"_s);
        QCOMPARE(fixture.continuationCalls, 2);

        fixture.mode = FaultService::HoldDelete;
        const auto deletion = f.invoke({{u"op"_s, u"delete"_s}});
        QTRY_COMPARE(fixture.held.member(), u"Delete"_s);
        const auto searches = fixture.searches;
        const auto oldKey = fixture.lastSearchedSlot;
        const auto old = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().ref.id != old.id && f.connection().connected);
        const auto current = f.invoke({{u"op"_s, u"get"_s}});
        QVERIFY(f.runtime.drain());
        QCOMPARE(fixture.searches, searches);
        fixture.mode = FaultService::Denied;
        QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/"_s))}));
        QTRY_COMPARE(*deletion, u"host-error"_s);
        QTRY_COMPARE(*current, u"secret_denied"_s);
        QTRY_COMPARE(fixture.searches, searches + 2);
        const auto searched = fixture.searchedSlots.sliced(searches);
        QCOMPARE(searched.count(oldKey), 1);
        QVERIFY(searched.first() != searched.last());
        QCOMPARE(fixture.deletes, 2);
        QCOMPARE(fixture.continuationCalls, 2);

        // A lost acknowledgement blocks its own slot. Other slots can still
        // reach the same service and receive its actual result.
        fixture.mode = FaultService::HoldDelete;
        const auto timed = f.invoke({{u"op"_s, u"delete"_s}, {u"deadline"_s, 700}});
        QTRY_COMPARE(fixture.held.member(), u"Delete"_s);
        QTRY_COMPARE(*timed, u"timeout"_s);
        const auto searchesAfterTimeout = fixture.searches;
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout);
        fixture.mode = FaultService::Denied;
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_denied"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout + 1);
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);
        QCOMPARE(fixture.searches, searchesAfterTimeout + 1);
        fixture.stop();
        QCOMPARE(f.call(u"get"_s), u"storage_unavailable"_s);

        FaultService recovery(u"synthetic-keyring-recovery"_s);
        QVERIFY(recovery.start());
        recovery.mode = FaultService::Locked;
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        recovery.mode = FaultService::HoldSearch;
        const auto beforeSelection = f.invoke({{u"op"_s, u"get"_s}});
        QTRY_COMPARE(recovery.held.member(), u"SearchItems"_s);
        QVERIFY(choose(manager, 1));
        QTRY_COMPARE(*beforeSelection, u"canceled"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.runtime.client().player()->queue().size(), 1);
        QCOMPARE(f.status().outboxBacklog, 1);
        QVERIFY(f.runtime.shutdown());
    }

    // The default outage never creates a vault. Native confirmation and unlock
    // preserve exact Unicode and v1 preserves the full credential byte range.
    void vaultWrite()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"storage_unavailable"_s);
        QVERIFY(!QFile::exists(vaultFile(f)));
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 2));
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QVERIFY(vaultAction(manager, true, passphrase, passphrase + u" ", false));
        QVERIFY(vaultAction(manager, true, QString(600, u'é'), QString(600, u'é'), false));
        QVERIFY(!QFile::exists(vaultFile(f)));

        QElapsedTimer timer;
        QTimer heartbeat;
        int ticks = 0;
        connect(&heartbeat, &QTimer::timeout, &manager, [&] { ++ticks; });
        heartbeat.start(2);
        timer.start();
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto elapsed = timer.elapsed();
        QVERIFY(ticks > 0);
        struct rusage usage{};
        QVERIFY(getrusage(RUSAGE_SELF, &usage) == 0);
        qInfo("Native vault create: %lld ms, %d UI timer ticks, process peak %ld KiB",
              static_cast<long long>(elapsed), ticks, usage.ru_maxrss);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"put"_s, u"second"_s, first, u"other"_s), u"ok"_s);
        QCOMPARE(f.storage().keys(), (QStringList{u"backend"_s, u"persistent"_s, u"state"_s}));
        const auto status = QJsonDocument(f.host()->handleIpc(u"extensions-status"_s, {})).toJson();
        QVERIFY(!status.contains("synthetic-credential-fixture"));
        QVERIFY(!status.contains("synthetic-vault-passphrase"));
        QVERIFY(!status.contains("extension-credentials"));

        // Hold the worker until the real v1 request has been admitted, then
        // lock through the manager before any stale value can be delivered.
        auto *pool = QThreadPool::globalInstance();
        const int oldLimit = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore workerStarted, releaseWorker;
        auto blocker = QtConcurrent::run([&] { workerStarted.release(); releaseWorker.acquire(); });
        const auto release = qScopeGuard([&] {
            releaseWorker.release();
            blocker.waitForFinished();
            pool->setMaxThreadCount(oldLimit);
        });
        QVERIFY(workerStarted.tryAcquire(1, 2000));
        const auto pending = f.invoke({{u"op"_s, u"arm-get"_s}});
        QTRY_VERIFY(std::ranges::any_of(f.status().readiness, [](const auto &status) {
            return status.reason == u"upstream_unavailable"_s;
        }));
        QVERIFY(lockVault(manager));
        releaseWorker.release();
        QTRY_COMPARE(*pending, u"canceled"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
    }

    void vaultReopen()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QCOMPARE(f.storage().value(u"backend"_s).toString(), u"passphrase"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        const auto fileBytes = [&f] {
            QFile file(vaultFile(f));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        const auto original = fileBytes();
        QVERIFY(!original.isEmpty());
        QVERIFY(vaultAction(manager, false, passphrase.normalized(QString::NormalizationForm_C)));
        QTRY_COMPARE(f.storage().value(u"state"_s).toString(), u"authentication-failed"_s);
        QVERIFY(fileBytes() == original);
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
        QElapsedTimer timer;
        timer.start();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        qInfo("Native vault unlock: %lld ms", static_cast<long long>(timer.elapsed()));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s, first, u"other"_s), u"ok"_s);
        const auto dir = QFileInfo(vaultFile(f)).absoluteFilePath();
        const auto parent = QFileInfo(dir).absolutePath();
        QVERIFY(QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto restore = qScopeGuard([&] {
            QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        QCOMPARE(f.call(u"delete"_s), u"storage_read_only"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(QFile::setPermissions(parent, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(f.call(u"delete"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
    }

    void vaultAfterDelete()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);
        QCOMPARE(f.call(u"get"_s, u"second"_s, first, u"other"_s), u"ok"_s);
    }

    void vaultRefuses()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_COMPARE(f.storage().value(u"state"_s).toString(), qEnvironmentVariable("MUZAITEN_VAULT_EXPECTED_STATE"));
        QCOMPARE(f.call(u"get"_s), u"secret_locked"_s);
    }

    void sessionToVault()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(choose(manager, 1));
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        QCOMPARE(copyNative(manager, 1, false), u"cancelled"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(copyNative(manager, 1).contains(u"Storage is locked"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto copied = copyNative(manager, 1);
        QVERIFY(copied.contains(u"credential (Destination verified)"_s));
        QVERIFY(copied.contains(u"other (No source value)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(choose(manager, 2));
        QVERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        const auto before = f.connection().ref;
        QCOMPARE(f.run({{u"op"_s, u"reopen"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().connected && f.connection().ref.generation > before.generation);
        QCOMPARE(f.run({{u"op"_s, u"get"_s}, {u"context"_s, before.toJson()}}), u"stale_connection"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.run({{u"op"_s, u"replace"_s}}), u"opening"_s);
        QTRY_VERIFY(f.connection().connected && f.connection().ref.id != before.id);
        QCOMPARE(f.call(u"get"_s), u"secret_missing"_s);

        // A previous transfer still identifies its own connection after an account change.
        const auto *report = manager.findChild<QLabel *>(u"extensionCopyStatus"_s);
        QVERIFY(report);
        const auto receipt = report->text();
        QVERIFY(receipt.contains(before.id));
        QVERIFY(!receipt.contains(f.connection().ref.id));
        QVERIFY(receipt.contains(first));
        QVERIFY(receipt.contains(u"From Memory for this session to Passphrase vault"_s));
    }

    void migrateKeyring()
    {
        Fixture f;
        QVERIFY(f.add(first));
        QVERIFY(f.start());
        QVERIFY(f.grant());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        QCOMPARE(f.call(u"put"_s, u"first"_s), u"ok"_s);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, true, passphrase, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        QVERIFY(copyNative(manager, 0).contains(u"credential (Destination verified)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QVERIFY(choose(manager, 2));
        QVERIFY(f.host()->secretVaultState().unlocked);
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        // One slot conflicts and the other reaches a real CreateItem before
        // the fixture refuses its verification GetSecret.
        QCOMPARE(f.call(u"put"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"put"_s, u"first"_s, first, u"other"_s), u"ok"_s);
        QVERIFY(qputenv("MUZAITEN_TEST_VOLATILE_KEYRING", "1"));
        const auto volatileCopy = copyNative(manager, 1);
        qunsetenv("MUZAITEN_TEST_VOLATILE_KEYRING");
        QVERIFY(volatileCopy.contains(u"other (The destination keyring is for this session only)"_s));
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
        QVERIFY(qputenv("MUZAITEN_TEST_FAIL_KEYRING_REREAD", "1"));
        const auto refused = copyNative(manager, 1);
        qunsetenv("MUZAITEN_TEST_FAIL_KEYRING_REREAD");
        QVERIFY(refused.contains(u"credential (Values conflict"_s));
        QVERIFY(refused.contains(u"other (Access denied)"_s));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
    }

    void retryKeyringMigration()
    {
        Fixture f;
        QVERIFY(f.start());
        QVERIFY(f.connectHelper());
        QTRY_VERIFY(f.connection().connected);
        ExtensionsDialog manager(&f.runtime.client());
        manager.show();
        QVERIFY(vaultAction(manager, false, passphrase));
        QTRY_VERIFY(f.host()->secretVaultState().unlocked);
        const auto retried = copyNative(manager, 1);
        QVERIFY(retried.contains(u"credential (Values conflict"_s));
        QVERIFY(retried.contains(u"other (Destination verified). Vault copy removed"_s));
        QCOMPARE(f.call(u"get"_s, u"second"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, {}, first, u"other"_s), u"secret_missing"_s);
        QVERIFY(choose(manager, 0));
        QCOMPARE(f.call(u"get"_s, u"first"_s), u"ok"_s);
        QCOMPARE(f.call(u"get"_s, u"first"_s, first, u"other"_s), u"ok"_s);
    }

    void createProbe()
    {
        const auto opened = openProbe(qEnvironmentVariable("MUZAITEN_STATE_ROOT"), true);
        QCOMPARE(opened.result, SecretResult::Ok);
    }

    void competeFirst() { compete(probeFirst, u"first"_s); }
    void competeSecond() { compete(probeSecond, u"second"_s); }

    void killBeforePublish()
    {
        const auto root = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        const auto opened = openProbe(root);
        QCOMPARE(opened.result, SecretResult::Ok);
        QByteArray output;
        int checks = 0;
        ExtensionSecretVault::access(root, probeScope, opened.key, probeInterrupted, SecretOperation::Put,
            "synthetic-credential-fixture-interrupted", output, [&checks] {
                if (++checks == 2) _exit(42);
                return true;
            });
        QFAIL("the fault hook did not interrupt publication");
    }

    void checkCompetingWrites()
    {
        const auto root = qEnvironmentVariable("MUZAITEN_STATE_ROOT");
        const auto opened = openProbe(root);
        QCOMPARE(opened.result, SecretResult::Ok);
        QByteArray output;
        QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, probeFirst, SecretOperation::DeleteIfEqual,
            "synthetic-credential-fixture-stale-source", output, [] { return true; }), SecretResult::Conflict);
        for (const auto &key : {probeFirst, probeSecond}) {
            QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, key, SecretOperation::Get, {},
                output, [] { return true; }), SecretResult::Ok);
            QVERIFY(output == QByteArrayView("synthetic-credential-fixture-competing"));
            ExtensionSecrets::wipe(output);
        }
        QCOMPARE(ExtensionSecretVault::access(root, probeScope, opened.key, probeInterrupted,
            SecretOperation::Get, {}, output, [] { return true; }), SecretResult::Missing);
    }

    void stateDirPermissionsAndVault()
    {
        const mode_t previousUmask = ::umask(0002);
        const auto restoreUmask = qScopeGuard([previousUmask] { ::umask(previousUmask); });

        const QDir base(qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        const auto modeOf = [](const QString &path) -> mode_t {
            struct stat info{};
            return ::lstat(QFile::encodeName(path).constData(), &info) == 0 ? info.st_mode : 0;
        };

        // Fresh combined profile root and leaves created under umask 0002 get 0700 and open the vault.
        const QString freshRoot = base.filePath(u"fresh-umask"_s);
        const AppPaths::Profile fresh{
            freshRoot,
            QDir(freshRoot).filePath(u"data"_s),
            QDir(freshRoot).filePath(u"state"_s),
            QDir(freshRoot).filePath(u"cache"_s),
            QDir(freshRoot).filePath(u"config"_s),
        };
        const QString freshState = AppPaths::stateDir(fresh, true);
        const QString freshData = AppPaths::dataDir(fresh, true);
        QVERIFY(S_ISDIR(modeOf(freshRoot)));
        QCOMPARE(modeOf(freshRoot) & 07777, mode_t(0700));
        QVERIFY(S_ISDIR(modeOf(freshState)));
        QCOMPARE(modeOf(freshState) & 07777, mode_t(0700));
        QVERIFY(S_ISDIR(modeOf(freshData)));
        QCOMPARE(modeOf(freshData) & 07777, mode_t(0700));
        QCOMPARE(openProbe(freshState, true).result, SecretResult::Ok);
        QCOMPARE(openProbe(freshState, false).result, SecretResult::Ok);

        // A stable profile-root symlink alias still creates missing leaves privately.
        const QString aliasTarget = base.filePath(u"alias-target"_s);
        const QString aliasRoot = base.filePath(u"alias-root"_s);
        QCOMPARE(::mkdir(QFile::encodeName(aliasTarget).constData(), 0700), 0);
        QCOMPARE(::symlink(QFile::encodeName(aliasTarget).constData(), QFile::encodeName(aliasRoot).constData()), 0);
        const AppPaths::Profile aliasProfile{
            aliasRoot,
            QDir(aliasRoot).filePath(u"data"_s),
            QDir(aliasRoot).filePath(u"state"_s),
            QDir(aliasRoot).filePath(u"cache"_s),
            QDir(aliasRoot).filePath(u"config"_s),
        };
        QCOMPARE(AppPaths::stateDir(aliasProfile, true), QDir(aliasRoot).filePath(u"state"_s));
        const QString aliasRealState = QDir(aliasTarget).filePath(u"state"_s);
        QVERIFY(S_ISDIR(modeOf(aliasRealState)));
        QCOMPARE(modeOf(aliasRealState) & 07777, mode_t(0700));
        QCOMPARE(openProbe(aliasRealState, true).result, SecretResult::Ok);

        // An existing user-owned broad managed directory is tightened to 0700.
        const QString broadRoot = base.filePath(u"broad-owned"_s);
        const QString broadState = QDir(broadRoot).filePath(u"state"_s);
        QVERIFY(QDir().mkpath(broadRoot));
        QCOMPARE(::mkdir(QFile::encodeName(broadState).constData(), 0775), 0);
        QCOMPARE(::chmod(QFile::encodeName(broadState).constData(), 0775), 0);
        QCOMPARE(modeOf(broadState) & 0777, mode_t(0775));
        const AppPaths::Profile broad{broadRoot, QDir(broadRoot).filePath(u"data"_s), broadState,
            QDir(broadRoot).filePath(u"cache"_s), QDir(broadRoot).filePath(u"config"_s)};
        QCOMPARE(AppPaths::stateDir(broad, true), broadState);
        QCOMPARE(modeOf(broadState) & 07777, mode_t(0700));
        QCOMPARE(openProbe(broadState, true).result, SecretResult::Ok);

        // An existing user-owned read-only managed directory keeps its read-only owner bits.
        const QString roRoot = base.filePath(u"readonly-owned"_s);
        const QString roState = QDir(roRoot).filePath(u"state"_s);
        QVERIFY(QDir().mkpath(roRoot));
        QCOMPARE(::mkdir(QFile::encodeName(roState).constData(), 0755), 0);
        QCOMPARE(::chmod(QFile::encodeName(roState).constData(), 0555), 0);
        const auto restoreRo = qScopeGuard([roState] { ::chmod(QFile::encodeName(roState).constData(), 0700); });
        const AppPaths::Profile roProfile{roRoot, QDir(roRoot).filePath(u"data"_s), roState,
            QDir(roRoot).filePath(u"cache"_s), QDir(roRoot).filePath(u"config"_s)};
        QCOMPARE(AppPaths::stateDir(roProfile, true), roState);
        QCOMPARE(modeOf(roState) & 07777, mode_t(0500));

        // An unreadable managed directory (0330) strips group/other bits without granting owner read.
        const QString unreadableRoot = base.filePath(u"unreadable-owned"_s);
        const QString unreadableState = QDir(unreadableRoot).filePath(u"state"_s);
        QVERIFY(QDir().mkpath(unreadableRoot));
        QCOMPARE(::mkdir(QFile::encodeName(unreadableState).constData(), 0700), 0);
        QCOMPARE(::chmod(QFile::encodeName(unreadableState).constData(), 0330), 0);
        const auto restoreUnreadable = qScopeGuard([unreadableState] {
            ::chmod(QFile::encodeName(unreadableState).constData(), 0700);
        });
        QCOMPARE(modeOf(unreadableState) & 07777, mode_t(0330));
        const AppPaths::Profile unreadableProfile{unreadableRoot, QDir(unreadableRoot).filePath(u"data"_s),
            unreadableState, QDir(unreadableRoot).filePath(u"cache"_s), QDir(unreadableRoot).filePath(u"config"_s)};
        QCOMPARE(AppPaths::stateDir(unreadableProfile, true), unreadableState);
        QCOMPARE(modeOf(unreadableState) & 07777, mode_t(0300));

        // Explicit CLI, env, and INI overrides preserve pre-existing shared directory permissions (02775),
        // while missing explicit leaves are still created privately (0700) and managed XDG defaults repair.
        {
            const QByteArray savedStateRoot = qgetenv("MUZAITEN_STATE_ROOT");
            const QByteArray savedCacheEnv = qgetenv("MUZAITEN_CACHE_DIR");
            const QByteArray savedXdgConfig = qgetenv("XDG_CONFIG_HOME");
            const QByteArray savedXdgState = qgetenv("XDG_STATE_HOME");
            const QByteArray savedXdgData = qgetenv("XDG_DATA_HOME");
            const QByteArray savedXdgCache = qgetenv("XDG_CACHE_HOME");
            const QVariant savedCliCache = qApp->property("muzaiten.cacheDir");
            const QVariant savedCliData = qApp->property("muzaiten.dataDir");
            const QVariant savedCliState = qApp->property("muzaiten.stateDir");
            const QVariant savedCliRoot = qApp->property("muzaiten.stateRoot");
            const auto restoreEnv = qScopeGuard([&] {
                qApp->setProperty("muzaiten.cacheDir", savedCliCache);
                qApp->setProperty("muzaiten.dataDir", savedCliData);
                qApp->setProperty("muzaiten.stateDir", savedCliState);
                qApp->setProperty("muzaiten.stateRoot", savedCliRoot);
                qputenv("MUZAITEN_STATE_ROOT", savedStateRoot);
                if (savedCacheEnv.isNull()) qunsetenv("MUZAITEN_CACHE_DIR");
                else qputenv("MUZAITEN_CACHE_DIR", savedCacheEnv);
                qputenv("XDG_CONFIG_HOME", savedXdgConfig);
                qputenv("XDG_STATE_HOME", savedXdgState);
                qputenv("XDG_DATA_HOME", savedXdgData);
                qputenv("XDG_CACHE_HOME", savedXdgCache);
            });

            // CLI --cache-dir pointing at an existing shared 02775 directory keeps 02775.
            const QString cliSharedCache = base.filePath(u"shared-cli-cache"_s);
            QCOMPARE(::mkdir(QFile::encodeName(cliSharedCache).constData(), 0775), 0);
            QCOMPARE(::chmod(QFile::encodeName(cliSharedCache).constData(), 02775), 0);
            QCOMPARE(modeOf(cliSharedCache) & 07777, mode_t(02775));
            qApp->setProperty("muzaiten.cacheDir", cliSharedCache);
            const AppPaths::Profile cliProfile = AppPaths::resolveProfile();
            QCOMPARE(cliProfile.cache, cliSharedCache);
            QVERIFY(cliProfile.cacheExplicit);
            QCOMPARE(AppPaths::cacheDir(cliProfile, true), cliSharedCache);
            QCOMPARE(modeOf(cliSharedCache) & 07777, mode_t(02775));

            // Missing explicit --cache-dir leaf is created privately (0700).
            const QString cliMissingCache = base.filePath(u"missing-cli-cache"_s);
            qApp->setProperty("muzaiten.cacheDir", cliMissingCache);
            const AppPaths::Profile cliMissingProfile = AppPaths::resolveProfile();
            QCOMPARE(AppPaths::cacheDir(cliMissingProfile, true), cliMissingCache);
            QVERIFY(S_ISDIR(modeOf(cliMissingCache)));
            QCOMPARE(modeOf(cliMissingCache) & 07777, mode_t(0700));
            qApp->setProperty("muzaiten.cacheDir", QVariant());

            // Env MUZAITEN_CACHE_DIR pointing at an existing 02775 dir (even named "muzaiten") keeps 02775.
            const QString envSharedCache = base.filePath(u"shared-env/muzaiten"_s);
            QVERIFY(QDir().mkpath(QFileInfo(envSharedCache).path()));
            QCOMPARE(::mkdir(QFile::encodeName(envSharedCache).constData(), 0775), 0);
            QCOMPARE(::chmod(QFile::encodeName(envSharedCache).constData(), 02775), 0);
            QCOMPARE(modeOf(envSharedCache) & 07777, mode_t(02775));
            qputenv("MUZAITEN_CACHE_DIR", QFile::encodeName(envSharedCache));
            const AppPaths::Profile envProfile = AppPaths::resolveProfile();
            QCOMPARE(envProfile.cache, envSharedCache);
            QVERIFY(envProfile.cacheExplicit);
            QCOMPARE(AppPaths::cacheDir(envProfile, true), envSharedCache);
            QCOMPARE(modeOf(envSharedCache) & 07777, mode_t(02775));
            qunsetenv("MUZAITEN_CACHE_DIR");

            // INI [paths] cache override keeps 02775 while managed XDG default state repairs to 0700.
            qunsetenv("MUZAITEN_STATE_ROOT");
            const QString xdgRoot = base.filePath(u"xdg-resolver"_s);
            const QString xdgConfig = QDir(xdgRoot).filePath(u"config"_s);
            const QString xdgState = QDir(xdgRoot).filePath(u"state"_s);
            const QString xdgData = QDir(xdgRoot).filePath(u"data"_s);
            const QString xdgCache = QDir(xdgRoot).filePath(u"cache"_s);
            QVERIFY(QDir().mkpath(QDir(xdgConfig).filePath(u"muzaiten"_s)));
            QVERIFY(QDir().mkpath(xdgState));
            const QString managedXdgState = QDir(xdgState).filePath(u"muzaiten"_s);
            QCOMPARE(::mkdir(QFile::encodeName(managedXdgState).constData(), 0775), 0);
            QCOMPARE(::chmod(QFile::encodeName(managedXdgState).constData(), 0775), 0);
            const QString iniSharedCache = base.filePath(u"shared-ini-cache"_s);
            QCOMPARE(::mkdir(QFile::encodeName(iniSharedCache).constData(), 0775), 0);
            QCOMPARE(::chmod(QFile::encodeName(iniSharedCache).constData(), 02775), 0);
            QFile conf(QDir(xdgConfig).filePath(u"muzaiten/muzaiten.conf"_s));
            QVERIFY(conf.open(QIODevice::WriteOnly | QIODevice::Text));
            QVERIFY(conf.write(QByteArray("[paths]\ncache=") + iniSharedCache.toUtf8() + '\n') > 0);
            conf.close();
            qputenv("XDG_CONFIG_HOME", QFile::encodeName(xdgConfig));
            qputenv("XDG_STATE_HOME", QFile::encodeName(xdgState));
            qputenv("XDG_DATA_HOME", QFile::encodeName(xdgData));
            qputenv("XDG_CACHE_HOME", QFile::encodeName(xdgCache));

            const AppPaths::Profile iniProfile = AppPaths::resolveProfile();
            QCOMPARE(iniProfile.cache, iniSharedCache);
            QVERIFY(iniProfile.cacheExplicit);
            QCOMPARE(iniProfile.state, managedXdgState);
            QVERIFY(!iniProfile.stateExplicit);
            QCOMPARE(AppPaths::cacheDir(iniProfile, true), iniSharedCache);
            QCOMPARE(modeOf(iniSharedCache) & 07777, mode_t(02775));
            QCOMPARE(AppPaths::stateDir(iniProfile, true), managedXdgState);
            QCOMPARE(modeOf(managedXdgState) & 07777, mode_t(0700));

            // Nested missing explicit overrides create every profile directory privately (0700)
            // in either access order under umask 0002, including through a stable symlink alias,
            // so the passphrase vault opens cleanly.
            const QString nestedStateRoot = base.filePath(u"nested-state-override"_s);
            const QString nestedDataInState = QDir(nestedStateRoot).filePath(u"data"_s);
            qApp->setProperty("muzaiten.stateDir", nestedStateRoot);
            qApp->setProperty("muzaiten.dataDir", nestedDataInState);
            const AppPaths::Profile dataInsideState = AppPaths::resolveProfile();
            QCOMPARE(AppPaths::dataDir(dataInsideState, true), nestedDataInState);
            QCOMPARE(AppPaths::stateDir(dataInsideState, true), nestedStateRoot);
            QCOMPARE(modeOf(nestedStateRoot) & 07777, mode_t(0700));
            QCOMPARE(modeOf(nestedDataInState) & 07777, mode_t(0700));
            QCOMPARE(openProbe(nestedStateRoot, true).result, SecretResult::Ok);

            const QString nestedDataRoot = base.filePath(u"nested-data-override"_s);
            const QString nestedStateInData = QDir(nestedDataRoot).filePath(u"state"_s);
            qApp->setProperty("muzaiten.dataDir", nestedDataRoot);
            qApp->setProperty("muzaiten.stateDir", nestedStateInData);
            const AppPaths::Profile stateInsideData = AppPaths::resolveProfile();
            QCOMPARE(AppPaths::stateDir(stateInsideData, true), nestedStateInData);
            QCOMPARE(AppPaths::dataDir(stateInsideData, true), nestedDataRoot);
            QCOMPARE(modeOf(nestedDataRoot) & 07777, mode_t(0700));
            QCOMPARE(modeOf(nestedStateInData) & 07777, mode_t(0700));
            QCOMPARE(openProbe(nestedStateInData, true).result, SecretResult::Ok);

            const QString aliasRealBase = base.filePath(u"alias-nested-real"_s);
            const QString aliasLinkBase = base.filePath(u"alias-nested-link"_s);
            QCOMPARE(::mkdir(QFile::encodeName(aliasRealBase).constData(), 0700), 0);
            QCOMPARE(::symlink(QFile::encodeName(aliasRealBase).constData(),
                               QFile::encodeName(aliasLinkBase).constData()), 0);
            // Spelling 1: data through canonical base, state through symlink alias.
            const QString aliasState1 = QDir(aliasLinkBase).filePath(u"state-via-alias"_s);
            const QString realState1 = QDir(aliasRealBase).filePath(u"state-via-alias"_s);
            const QString realData1 = QDir(realState1).filePath(u"data"_s);
            qApp->setProperty("muzaiten.stateDir", aliasState1);
            qApp->setProperty("muzaiten.dataDir", realData1);
            const AppPaths::Profile aliasedNested1 = AppPaths::resolveProfile();
            QCOMPARE(AppPaths::dataDir(aliasedNested1, true), realData1);
            QCOMPARE(AppPaths::stateDir(aliasedNested1, true), aliasState1);
            QCOMPARE(modeOf(realState1) & 0077, mode_t(0));
            QCOMPARE(modeOf(realState1) & 0700, mode_t(0700));
            QCOMPARE(modeOf(realData1) & 0077, mode_t(0));
            QCOMPARE(modeOf(realData1) & 0700, mode_t(0700));
            QCOMPARE(openProbe(realState1, true).result, SecretResult::Ok);
            QCOMPARE(openProbe(realState1, false).result, SecretResult::Ok);
            // Spelling 2: data through symlink alias, state through canonical base.
            const QString realState2 = QDir(aliasRealBase).filePath(u"state-via-real"_s);
            const QString aliasData2 = QDir(aliasLinkBase).filePath(u"state-via-real/data"_s);
            const QString realData2 = QDir(realState2).filePath(u"data"_s);
            qApp->setProperty("muzaiten.stateDir", realState2);
            qApp->setProperty("muzaiten.dataDir", aliasData2);
            const AppPaths::Profile aliasedNested2 = AppPaths::resolveProfile();
            QCOMPARE(AppPaths::dataDir(aliasedNested2, true), aliasData2);
            QCOMPARE(AppPaths::stateDir(aliasedNested2, true), realState2);
            QCOMPARE(modeOf(realState2) & 0077, mode_t(0));
            QCOMPARE(modeOf(realState2) & 0700, mode_t(0700));
            QCOMPARE(modeOf(realData2) & 0077, mode_t(0));
            QCOMPARE(modeOf(realData2) & 0700, mode_t(0700));
            QCOMPARE(openProbe(realState2, true).result, SecretResult::Ok);
            QCOMPARE(openProbe(realState2, false).result, SecretResult::Ok);

            // Relative dangling state aliases containing missing/.. resolve to the
            // configured state directory so sibling data creation keeps state at 0700.
            {
                const QString dottedBase1 = base.filePath(u"dotted-alias-child"_s);
                QCOMPARE(::mkdir(QFile::encodeName(dottedBase1).constData(), 0700), 0);
                const QString dottedStateLink1 = QDir(dottedBase1).filePath(u"state-link"_s);
                QCOMPARE(::symlink("state/missing/..", QFile::encodeName(dottedStateLink1).constData()), 0);
                const QString dottedRealState1 = QDir(dottedBase1).filePath(u"state"_s);
                const QString dottedData1 = QDir(dottedBase1).filePath(u"state/missing/data"_s);
                qApp->setProperty("muzaiten.stateDir", dottedStateLink1);
                qApp->setProperty("muzaiten.dataDir", dottedData1);
                const AppPaths::Profile dottedProfile1 = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::dataDir(dottedProfile1, true), dottedData1);
                QCOMPARE(AppPaths::stateDir(dottedProfile1, true), dottedStateLink1);
                struct stat linkStat{};
                struct stat realStat{};
                QCOMPARE(::stat(QFile::encodeName(dottedStateLink1).constData(), &linkStat), 0);
                QCOMPARE(::stat(QFile::encodeName(dottedRealState1).constData(), &realStat), 0);
                QCOMPARE(linkStat.st_dev, realStat.st_dev);
                QCOMPARE(linkStat.st_ino, realStat.st_ino);
                QCOMPARE(realStat.st_mode & 0077, mode_t(0));
                QCOMPARE(realStat.st_mode & 0700, mode_t(0700));
                QCOMPARE(modeOf(dottedData1) & 0077, mode_t(0));
                QCOMPARE(modeOf(dottedData1) & 0700, mode_t(0700));
                QCOMPARE(openProbe(dottedRealState1, true).result, SecretResult::Ok);

                const QString dottedBase2 = base.filePath(u"dotted-alias-sibling"_s);
                QCOMPARE(::mkdir(QFile::encodeName(dottedBase2).constData(), 0700), 0);
                const QString dottedStateLink2 = QDir(dottedBase2).filePath(u"state-link"_s);
                QCOMPARE(::symlink("missing/../state", QFile::encodeName(dottedStateLink2).constData()), 0);
                const QString dottedRealState2 = QDir(dottedBase2).filePath(u"state"_s);
                const QString dottedData2 = QDir(dottedRealState2).filePath(u"data"_s);
                qApp->setProperty("muzaiten.stateDir", dottedStateLink2);
                qApp->setProperty("muzaiten.dataDir", dottedData2);
                const AppPaths::Profile dottedProfile2 = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::dataDir(dottedProfile2, true), dottedData2);
                QCOMPARE(modeOf(dottedRealState2) & 0077, mode_t(0));
                QCOMPARE(modeOf(dottedRealState2) & 0700, mode_t(0700));
                QCOMPARE(AppPaths::stateDir(dottedProfile2, true), dottedStateLink2);
                QCOMPARE(::stat(QFile::encodeName(dottedStateLink2).constData(), &linkStat), 0);
                QCOMPARE(::stat(QFile::encodeName(dottedRealState2).constData(), &realStat), 0);
                QCOMPARE(linkStat.st_dev, realStat.st_dev);
                QCOMPARE(linkStat.st_ino, realStat.st_ino);
                QCOMPARE(realStat.st_mode & 0077, mode_t(0));
                QCOMPARE(realStat.st_mode & 0700, mode_t(0700));
                QCOMPARE(openProbe(dottedRealState2, true).result, SecretResult::Ok);

                // Re-entering a just-created parent through a second symlink alias
                // keeps the configured state directory directly below it private (0700).
                for (const bool absoluteSecondAlias : {false, true}) {
                    for (const bool stateViaAlias : {false, true}) {
                        const QString suffix = QStringLiteral("%1-%2")
                            .arg(absoluteSecondAlias ? u"abs"_s : u"rel"_s,
                                 stateViaAlias ? u"alias"_s : u"direct"_s);
                        const QString reenterBase = base.filePath(u"reenter-parent-"_s + suffix);
                        QCOMPARE(::mkdir(QFile::encodeName(reenterBase).constData(), 0700), 0);
                        const QString realParent = QDir(reenterBase).filePath(u"parent"_s);
                        const QString secondAlias = QDir(reenterBase).filePath(u"parent-alias"_s);
                        const QByteArray secondTarget = absoluteSecondAlias
                            ? QFile::encodeName(realParent)
                            : QByteArray("parent");
                        QCOMPARE(::symlink(secondTarget.constData(),
                                           QFile::encodeName(secondAlias).constData()), 0);
                        const QString entryAlias = QDir(reenterBase).filePath(u"data-entry"_s);
                        QCOMPARE(::symlink("parent/../parent-alias",
                                           QFile::encodeName(entryAlias).constData()), 0);

                        const QString realState = QDir(realParent).filePath(u"state"_s);
                        const QString configuredState = stateViaAlias
                            ? QDir(secondAlias).filePath(u"state"_s)
                            : realState;
                        const QString configuredData = QDir(entryAlias).filePath(u"state/data"_s);
                        const QString realData = QDir(realState).filePath(u"data"_s);
                        qApp->setProperty("muzaiten.stateDir", configuredState);
                        qApp->setProperty("muzaiten.dataDir", configuredData);
                        const AppPaths::Profile reenterProfile = AppPaths::resolveProfile();
                        QCOMPARE(AppPaths::dataDir(reenterProfile, true), configuredData);
                        QCOMPARE(modeOf(realState) & 0077, mode_t(0));
                        QCOMPARE(modeOf(realState) & 0700, mode_t(0700));
                        QCOMPARE(modeOf(realData) & 0077, mode_t(0));
                        QCOMPARE(modeOf(realData) & 0700, mode_t(0700));
                        QCOMPARE(AppPaths::stateDir(reenterProfile, true), configuredState);
                        QCOMPARE(::stat(QFile::encodeName(secondAlias).constData(), &linkStat), 0);
                        QCOMPARE(::stat(QFile::encodeName(realParent).constData(), &realStat), 0);
                        QCOMPARE(linkStat.st_dev, realStat.st_dev);
                        QCOMPARE(linkStat.st_ino, realStat.st_ino);
                        QCOMPARE(openProbe(realState, true).result, SecretResult::Ok);
                    }
                }

                // Dangling aliases whose symlink target contains raw non-UTF-8 bytes create
                // the exact raw-byte target at 0700 without U+FFFD replacement siblings.
                {
                    const QString rawBase = base.filePath(u"raw-nonutf8-alias"_s);
                    QCOMPARE(::mkdir(QFile::encodeName(rawBase).constData(), 0700), 0);
                    const QByteArray rawBaseBytes = QFile::encodeName(rawBase);

                    const QString leafAlias = QDir(rawBase).filePath(u"state-leaf-alias"_s);
                    const QByteArray leafTargetBytes("state-\xe9", 7);
                    const QByteArray rawLeafTarget = rawBaseBytes + '/' + leafTargetBytes;
                    const QByteArray mangledLeafTarget = rawBaseBytes + "/state-\xef\xbf\xbd";
                    QCOMPARE(::symlink(leafTargetBytes.constData(),
                                       QFile::encodeName(leafAlias).constData()), 0);
                    const QString plainData = QDir(rawBase).filePath(u"plain-data"_s);
                    qApp->setProperty("muzaiten.stateDir", leafAlias);
                    qApp->setProperty("muzaiten.dataDir", plainData);
                    const AppPaths::Profile rawLeafProfile = AppPaths::resolveProfile();
                    QCOMPARE(AppPaths::stateDir(rawLeafProfile, true), leafAlias);
                    struct stat rawTargetStat{};
                    struct stat rawLinkStat{};
                    struct stat mangledStat{};
                    QCOMPARE(::lstat(rawLeafTarget.constData(), &rawTargetStat), 0);
                    QVERIFY(S_ISDIR(rawTargetStat.st_mode));
                    QCOMPARE(rawTargetStat.st_mode & 0077, mode_t(0));
                    QCOMPARE(rawTargetStat.st_mode & 0700, mode_t(0700));
                    QCOMPARE(::stat(QFile::encodeName(leafAlias).constData(), &rawLinkStat), 0);
                    QCOMPARE(rawLinkStat.st_dev, rawTargetStat.st_dev);
                    QCOMPARE(rawLinkStat.st_ino, rawTargetStat.st_ino);
                    errno = 0;
                    QCOMPARE(::lstat(mangledLeafTarget.constData(), &mangledStat), -1);
                    QCOMPARE(errno, ENOENT);

                    const QString nestedAlias = QDir(rawBase).filePath(u"state-nested-alias"_s);
                    const QByteArray nestedTargetBytes("missing-\xe9/state-\xe9", 17);
                    const QByteArray rawNestedState = rawBaseBytes + '/' + nestedTargetBytes;
                    const QByteArray rawNestedData = rawNestedState + "/data";
                    const QByteArray mangledNestedParent = rawBaseBytes + "/missing-\xef\xbf\xbd";
                    QCOMPARE(::symlink(nestedTargetBytes.constData(),
                                       QFile::encodeName(nestedAlias).constData()), 0);
                    const QString nestedData = QDir(nestedAlias).filePath(u"data"_s);
                    qApp->setProperty("muzaiten.stateDir", nestedAlias);
                    qApp->setProperty("muzaiten.dataDir", nestedData);
                    const AppPaths::Profile rawNestedProfile = AppPaths::resolveProfile();
                    QCOMPARE(AppPaths::dataDir(rawNestedProfile, true), nestedData);
                    QCOMPARE(AppPaths::stateDir(rawNestedProfile, true), nestedAlias);
                    QCOMPARE(::lstat(rawNestedState.constData(), &rawTargetStat), 0);
                    QVERIFY(S_ISDIR(rawTargetStat.st_mode));
                    QCOMPARE(rawTargetStat.st_mode & 0077, mode_t(0));
                    QCOMPARE(rawTargetStat.st_mode & 0700, mode_t(0700));
                    QCOMPARE(::stat(QFile::encodeName(nestedAlias).constData(), &rawLinkStat), 0);
                    QCOMPARE(rawLinkStat.st_dev, rawTargetStat.st_dev);
                    QCOMPARE(rawLinkStat.st_ino, rawTargetStat.st_ino);
                    struct stat rawDataStat{};
                    QCOMPARE(::lstat(rawNestedData.constData(), &rawDataStat), 0);
                    QVERIFY(S_ISDIR(rawDataStat.st_mode));
                    QCOMPARE(rawDataStat.st_mode & 0077, mode_t(0));
                    QCOMPARE(rawDataStat.st_mode & 0700, mode_t(0700));
                    errno = 0;
                    QCOMPARE(::lstat(mangledNestedParent.constData(), &mangledStat), -1);
                    QCOMPARE(errno, ENOENT);
                }

                // Unresolved profile targets preserve restrictive 0700 ancestor creation.
                const QString loopBase = base.filePath(u"unresolved-loop-base"_s);
                QCOMPARE(::mkdir(QFile::encodeName(loopBase).constData(), 0700), 0);
                const QString loopA = QDir(loopBase).filePath(u"loop-a"_s);
                const QString loopB = QDir(loopBase).filePath(u"loop-b"_s);
                QCOMPARE(::symlink("loop-b", QFile::encodeName(loopA).constData()), 0);
                QCOMPARE(::symlink("loop-a", QFile::encodeName(loopB).constData()), 0);
                const QString ambiguousParent = QDir(loopBase).filePath(u"ambiguous-parent"_s);
                const QString ambiguousData = QDir(ambiguousParent).filePath(u"data"_s);
                qApp->setProperty("muzaiten.stateDir", loopA);
                qApp->setProperty("muzaiten.dataDir", ambiguousData);
                const AppPaths::Profile loopProfile = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::dataDir(loopProfile, true), ambiguousData);
                QCOMPARE(modeOf(ambiguousParent) & 0077, mode_t(0));
                QCOMPARE(modeOf(ambiguousParent) & 0700, mode_t(0700));
                QCOMPARE(modeOf(ambiguousData) & 0077, mode_t(0));
                QCOMPARE(modeOf(ambiguousData) & 0700, mode_t(0700));
            }

            // Dangling absolute and relative state aliases (both parent and leaf)
            // create missing targets at 0700 even when stateDir runs before dataDir.
            for (const bool absoluteTarget : {false, true}) {
                const QString suffix = absoluteTarget ? u"abs"_s : u"rel"_s;
                const QString danglingBase = base.filePath(u"dangling-state-"_s + suffix);
                QCOMPARE(::mkdir(QFile::encodeName(danglingBase).constData(), 0700), 0);

                // Parent dangling alias.
                const QString parentAlias = QDir(danglingBase).filePath(u"parent-alias"_s);
                const QString parentTarget = QDir(danglingBase).filePath(u"missing-parent"_s);
                const QByteArray parentLinkValue = absoluteTarget
                    ? QFile::encodeName(parentTarget)
                    : QByteArray("missing-parent");
                QCOMPARE(::symlink(parentLinkValue.constData(), QFile::encodeName(parentAlias).constData()), 0);
                const QString stateViaParent = QDir(parentAlias).filePath(u"state"_s);
                const QString realParentState = QDir(parentTarget).filePath(u"state"_s);
                const QString realParentData = QDir(realParentState).filePath(u"data"_s);
                qApp->setProperty("muzaiten.stateDir", stateViaParent);
                qApp->setProperty("muzaiten.dataDir", realParentData);
                const AppPaths::Profile parentProfile = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::stateDir(parentProfile, true), stateViaParent);
                QCOMPARE(modeOf(realParentState) & 0077, mode_t(0));
                QCOMPARE(modeOf(realParentState) & 0700, mode_t(0700));
                QCOMPARE(AppPaths::dataDir(parentProfile, true), realParentData);
                QCOMPARE(modeOf(realParentData) & 0077, mode_t(0));
                QCOMPARE(modeOf(realParentData) & 0700, mode_t(0700));
                QCOMPARE(openProbe(realParentState, true).result, SecretResult::Ok);

                // Leaf dangling alias.
                const QString leafAlias = QDir(danglingBase).filePath(u"leaf-alias"_s);
                const QString realLeafState = QDir(danglingBase).filePath(u"missing-leaf-state"_s);
                const QByteArray leafLinkValue = absoluteTarget
                    ? QFile::encodeName(realLeafState)
                    : QByteArray("missing-leaf-state");
                QCOMPARE(::symlink(leafLinkValue.constData(), QFile::encodeName(leafAlias).constData()), 0);
                const QString realLeafData = QDir(realLeafState).filePath(u"data"_s);
                qApp->setProperty("muzaiten.stateDir", leafAlias);
                qApp->setProperty("muzaiten.dataDir", realLeafData);
                const AppPaths::Profile leafProfile = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::stateDir(leafProfile, true), leafAlias);
                QCOMPARE(modeOf(realLeafState) & 0077, mode_t(0));
                QCOMPARE(modeOf(realLeafState) & 0700, mode_t(0700));
                QCOMPARE(AppPaths::dataDir(leafProfile, true), realLeafData);
                QCOMPARE(modeOf(realLeafData) & 0077, mode_t(0));
                QCOMPARE(modeOf(realLeafData) & 0700, mode_t(0700));
                QCOMPARE(openProbe(realLeafState, true).result, SecretResult::Ok);
            }
            qApp->setProperty("muzaiten.dataDir", QVariant());
            qApp->setProperty("muzaiten.stateDir", QVariant());

            // Protected explicit paths carried onto a derived runtime profile preserve
            // the target directory's mode even when accessed through a managed runtime category.
            {
                const QString derivedRoot = base.filePath(u"derived-protected-root"_s);
                const QString derivedConfig = QDir(derivedRoot).filePath(u"config"_s);
                QVERIFY(QDir().mkpath(derivedRoot));
                QCOMPARE(::mkdir(QFile::encodeName(derivedConfig).constData(), 0755), 0);
                QCOMPARE(::chmod(QFile::encodeName(derivedConfig).constData(), 02755), 0);
                const QString explicitAlias = base.filePath(u"derived-explicit-alias"_s);
                QCOMPARE(::symlink(QFile::encodeName(derivedConfig).constData(),
                                   QFile::encodeName(explicitAlias).constData()), 0);
                AppPaths::Profile derivedProfile{
                    derivedRoot,
                    QDir(derivedRoot).filePath(u"data"_s),
                    QDir(derivedRoot).filePath(u"state"_s),
                    QDir(derivedRoot).filePath(u"cache"_s),
                    derivedConfig,
                };
                derivedProfile.protectedExplicitPaths = {explicitAlias};
                QString configErr;
                QCOMPARE(AppPaths::configDir(derivedProfile, true, &configErr), derivedConfig);
                QVERIFY(configErr.isEmpty());
                QCOMPARE(modeOf(derivedConfig) & 07777, mode_t(02755));
            }

            // An explicit override for one category sharing a pre-existing 02775 default directory
            // for another category suppresses automatic repair on that directory (direct or via symlink).
            const QString sharedXdgRoot = base.filePath(u"shared-explicit-category"_s);
            const QString sharedXdgState = QDir(sharedXdgRoot).filePath(u"state"_s);
            const QString sharedDefaultState = QDir(sharedXdgState).filePath(u"muzaiten"_s);
            QVERIFY(QDir().mkpath(sharedXdgState));
            QCOMPARE(::mkdir(QFile::encodeName(sharedDefaultState).constData(), 0775), 0);
            QCOMPARE(::chmod(QFile::encodeName(sharedDefaultState).constData(), 02775), 0);
            QCOMPARE(modeOf(sharedDefaultState) & 07777, mode_t(02775));
            qputenv("XDG_STATE_HOME", QFile::encodeName(sharedXdgState));
            qputenv("XDG_DATA_HOME", QFile::encodeName(QDir(sharedXdgRoot).filePath(u"data"_s)));
            qputenv("XDG_CACHE_HOME", QFile::encodeName(QDir(sharedXdgRoot).filePath(u"cache"_s)));
            qputenv("XDG_CONFIG_HOME", QFile::encodeName(QDir(sharedXdgRoot).filePath(u"config"_s)));

            qApp->setProperty("muzaiten.cacheDir", sharedDefaultState);
            const AppPaths::Profile directShared = AppPaths::resolveProfile();
            QVERIFY(directShared.cacheExplicit);
            QVERIFY(!directShared.stateExplicit);
            QCOMPARE(AppPaths::stateDir(directShared, true), sharedDefaultState);
            QCOMPARE(AppPaths::cacheDir(directShared, true), sharedDefaultState);
            QCOMPARE(modeOf(sharedDefaultState) & 07777, mode_t(02775));

            const QString sharedCacheAlias = QDir(sharedXdgRoot).filePath(u"cache-alias"_s);
            QCOMPARE(::symlink(QFile::encodeName(sharedDefaultState).constData(),
                               QFile::encodeName(sharedCacheAlias).constData()), 0);
            qApp->setProperty("muzaiten.cacheDir", sharedCacheAlias);
            const AppPaths::Profile aliasShared = AppPaths::resolveProfile();
            QVERIFY(aliasShared.cacheExplicit);
            QVERIFY(!aliasShared.stateExplicit);
            QCOMPARE(AppPaths::stateDir(aliasShared, true), sharedDefaultState);
            QCOMPARE(modeOf(sharedDefaultState) & 07777, mode_t(02775));
            qApp->setProperty("muzaiten.cacheDir", QVariant());

            // Creating new private directories inside a pre-existing 02775 setgid parent
            // preserves the parent's 02775 mode and creates owner-only leaves and roots
            // with zero group/other permissions on both tmpfs and Btrfs, opening the vault cleanly.
            const auto verifySetgidParent = [&](const QDir &probeBase) {
                const QString sgidParent = probeBase.filePath(u"shared-sgid-parent"_s);
                QCOMPARE(::mkdir(QFile::encodeName(sgidParent).constData(), 0775), 0);
                QCOMPARE(::chmod(QFile::encodeName(sgidParent).constData(), 02775), 0);
                QCOMPARE(modeOf(sgidParent) & 07777, mode_t(02775));
                const QString sgidNestedState = QDir(sgidParent).filePath(u"state"_s);
                qApp->setProperty("muzaiten.dataDir", sgidParent);
                qApp->setProperty("muzaiten.stateDir", sgidNestedState);
                const AppPaths::Profile sgidNested = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::stateDir(sgidNested, true), sgidNestedState);
                QCOMPARE(AppPaths::dataDir(sgidNested, true), sgidParent);
                QCOMPARE(modeOf(sgidParent) & 07777, mode_t(02775));
                QVERIFY(S_ISDIR(modeOf(sgidNestedState)));
                QCOMPARE(modeOf(sgidNestedState) & 0077, mode_t(0));
                QCOMPARE(modeOf(sgidNestedState) & 0700, mode_t(0700));
                QCOMPARE(openProbe(sgidNestedState, true).result, SecretResult::Ok);
                QCOMPARE(openProbe(sgidNestedState, false).result, SecretResult::Ok);

                qApp->setProperty("muzaiten.dataDir", QVariant());
                qApp->setProperty("muzaiten.stateDir", QVariant());
                const QString sgidCombinedRoot = QDir(sgidParent).filePath(u"combined-root"_s);
                const QString sgidCombinedState = QDir(sgidCombinedRoot).filePath(u"state"_s);
                qApp->setProperty("muzaiten.stateRoot", sgidCombinedRoot);
                const AppPaths::Profile sgidCombined = AppPaths::resolveProfile();
                QCOMPARE(AppPaths::stateDir(sgidCombined, true), sgidCombinedState);
                QCOMPARE(modeOf(sgidParent) & 07777, mode_t(02775));
                QVERIFY(S_ISDIR(modeOf(sgidCombinedRoot)));
                QCOMPARE(modeOf(sgidCombinedRoot) & 0077, mode_t(0));
                QCOMPARE(modeOf(sgidCombinedRoot) & 0700, mode_t(0700));
                QVERIFY(S_ISDIR(modeOf(sgidCombinedState)));
                QCOMPARE(modeOf(sgidCombinedState) & 0077, mode_t(0));
                QCOMPARE(modeOf(sgidCombinedState) & 0700, mode_t(0700));
                QCOMPARE(openProbe(sgidCombinedState, true).result, SecretResult::Ok);
                QCOMPARE(openProbe(sgidCombinedState, false).result, SecretResult::Ok);
                qApp->setProperty("muzaiten.stateRoot", QVariant());
            };
            verifySetgidParent(base);
            QTemporaryDir buildFsProbe(QDir(QCoreApplication::applicationDirPath())
                                           .filePath(u"sgid-fs-probe-XXXXXX"_s));
            if (buildFsProbe.isValid()) {
                verifySetgidParent(QDir(buildFsProbe.path()));
            }
        }

        // Negative control: a managed leaf symlink is not followed and its broad target stays refused.
        const QString symLeafRoot = base.filePath(u"symlink-leaf-root"_s);
        const QString symTarget = base.filePath(u"symlink-target"_s);
        const QString symLink = QDir(symLeafRoot).filePath(u"state"_s);
        QVERIFY(QDir().mkpath(symLeafRoot));
        QCOMPARE(::mkdir(QFile::encodeName(symTarget).constData(), 0775), 0);
        QCOMPARE(::chmod(QFile::encodeName(symTarget).constData(), 0775), 0);
        QCOMPARE(::symlink(QFile::encodeName(symTarget).constData(), QFile::encodeName(symLink).constData()), 0);
        const AppPaths::Profile symProfile{symLeafRoot, QDir(symLeafRoot).filePath(u"data"_s), symLink,
            QDir(symLeafRoot).filePath(u"cache"_s), QDir(symLeafRoot).filePath(u"config"_s)};
        QCOMPARE(AppPaths::stateDir(symProfile, true), symLink);
        QVERIFY(S_ISLNK(modeOf(symLink)));
        QCOMPARE(modeOf(symTarget) & 0777, mode_t(0775));
        QCOMPARE(openProbe(symLink, true).result, SecretResult::Damaged);
        QCOMPARE(openProbe(symTarget, true).result, SecretResult::Denied);

        // Negative control: a parent symlink prevents permission repair on an existing leaf.
        const QString realParent = base.filePath(u"symlink-parent-real"_s);
        const QString realParentState = QDir(realParent).filePath(u"state"_s);
        const QString symParent = base.filePath(u"symlink-parent-link"_s);
        QVERIFY(QDir().mkpath(realParent));
        QCOMPARE(::mkdir(QFile::encodeName(realParentState).constData(), 0775), 0);
        QCOMPARE(::chmod(QFile::encodeName(realParentState).constData(), 0775), 0);
        QCOMPARE(::symlink(QFile::encodeName(realParent).constData(), QFile::encodeName(symParent).constData()), 0);
        const AppPaths::Profile symParentProfile{symParent, QDir(symParent).filePath(u"data"_s),
            QDir(symParent).filePath(u"state"_s), QDir(symParent).filePath(u"cache"_s),
            QDir(symParent).filePath(u"config"_s)};
        QCOMPARE(AppPaths::stateDir(symParentProfile, true), QDir(symParent).filePath(u"state"_s));
        QVERIFY(S_ISLNK(modeOf(symParent)));
        QCOMPARE(modeOf(realParentState) & 0777, mode_t(0775));
        QCOMPARE(openProbe(realParentState, true).result, SecretResult::Denied);

        // Negative control: tampered group-writable or other-writable directories stay refused.
        for (const mode_t mode : {mode_t(0775), mode_t(0757)}) {
            const QString tampered = base.filePath(QStringLiteral("tampered-%1").arg(mode, 0, 8));
            QCOMPARE(::mkdir(QFile::encodeName(tampered).constData(), 0700), 0);
            QCOMPARE(::chmod(QFile::encodeName(tampered).constData(), mode), 0);
            QCOMPARE(openProbe(tampered, true).result, SecretResult::Denied);
        }

        // Negative control: a foreign-owned directory whose mode passes the writability check is never modified and is refused.
        if (::geteuid() != 0) {
            QString foreign;
            mode_t before = 0;
            for (const QString &candidate : {u"/usr"_s, u"/etc"_s, u"/"_s}) {
                struct stat info{};
                if (::lstat(QFile::encodeName(candidate).constData(), &info) == 0
                    && S_ISDIR(info.st_mode) && info.st_uid != ::geteuid() && (info.st_mode & 0022) == 0) {
                    foreign = candidate;
                    before = info.st_mode;
                    break;
                }
            }
            QVERIFY(!foreign.isEmpty());
            QCOMPARE(before & 0022, mode_t(0));
            const AppPaths::Profile foreignProfile{{}, {}, foreign, {}, {}};
            QCOMPARE(AppPaths::stateDir(foreignProfile, true), foreign);
            QCOMPARE(modeOf(foreign), before);
            QCOMPARE(openProbe(foreign, false).result, SecretResult::Denied);
        }
    }

    void openVaultNotifications()
    {
        const QDir base(qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        const QString state = base.filePath(u"state"_s);
        QCOMPARE(::mkdir(QFile::encodeName(state).constData(), 0700), 0);
        ExtensionSecrets secrets({base.path(), base.filePath(u"config"_s), state, base.filePath(u"data"_s)},
                                 state, ExtensionSecretBackend::Passphrase);

        QList<ExtensionSecrets::VaultState> events;
        secrets.vaultChanged = [&] { events.append(secrets.vaultState()); };

        // Synchronous invalid passphrase rejection notifies vaultChanged immediately.
        secrets.openVault(true, {});
        QCOMPARE(events.size(), 1);
        QVERIFY(!events.first().opening);
        QVERIFY(!events.first().unlocked);
        QCOMPARE(events.first().result, SecretResult::InvalidPassphrase);

        // Starting vault creation notifies vaultChanged synchronously with opening=true.
        events.clear();
        secrets.openVault(true, ExtensionSecrets::passphrase(passphrase));
        QCOMPARE(events.size(), 1);
        QVERIFY(events.first().opening);
        QVERIFY(!events.first().unlocked);
        QTRY_COMPARE(events.size(), 2);
        QVERIFY(!events.last().opening);
        QVERIFY(events.last().unlocked);
        QCOMPARE(events.last().result, SecretResult::Ok);

        // Hold the worker pool so idle() is false, then verify synchronous Busy rejection notifies vaultChanged.
        secrets.lockVault();
        QVERIFY(!secrets.vaultState().unlocked);
        events.clear();

        auto *pool = QThreadPool::globalInstance();
        const int oldLimit = pool->maxThreadCount();
        pool->setMaxThreadCount(1);
        QSemaphore workerStarted, releaseWorker;
        auto blocker = QtConcurrent::run([&] {
            workerStarted.release();
            releaseWorker.acquire();
        });
        const auto cleanup = qScopeGuard([&] {
            releaseWorker.release();
            blocker.waitForFinished();
            pool->setMaxThreadCount(oldLimit);
            (void)QTest::qWaitFor([&] { return secrets.idle(); }, 5000);
        });
        QVERIFY(workerStarted.tryAcquire(1, 2000));

        const auto queuedDone = std::make_shared<std::atomic_bool>(false);
        secrets.requestScrobbler(ExtensionSecretBackend::Keyring, officialId, u"initial"_s,
            ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
            [queuedDone](SecretResult, QByteArrayView) { queuedDone->store(true); });
        QVERIFY(!secrets.idle());

        secrets.openVault(false, ExtensionSecrets::passphrase(passphrase));
        QCOMPARE(events.size(), 1);
        QVERIFY(!events.first().opening);
        QVERIFY(!events.first().unlocked);
        QCOMPARE(events.first().result, SecretResult::Busy);

        releaseWorker.release();
        QTRY_VERIFY(queuedDone->load() && secrets.idle());
    }

    void volatileKeyringProbe()
    {
        FaultService fixture(u"synthetic-volatile-keyring"_s);
        QVERIFY(fixture.start());
        fixture.mode = FaultService::VolatileDefault;

        {
            Fixture f;
            QVERIFY(f.start());
            auto &core = f.runtime.core();

            // A persistent scrobbler read rejects a volatile session keyring even when no item exists yet.
            const auto probeResult = std::make_shared<std::optional<SecretResult>>();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::VolatileDestination);
            const QString initialSlotKey = fixture.lastSearchedSlot;
            QVERIFY(!initialSlotKey.isEmpty());

            // Delete does not require a persistent destination and reports Missing.
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Delete, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::Missing);

            // Non-persistent extension Get still reports Missing.
            probeResult->reset();
            core.scrobbleSecrets().request(first, QByteArrayLiteral("fp"), u"conn"_s, slot,
                SecretOperation::Get, {}, QDeadlineTimer(5000, Qt::PreciseTimer), [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::Missing);

            // Last.fm authentication stops at the storage probe instead of launching browser OAuth.
            QSignalSpy authFailed(&core, &AppCore::lastFmAuthenticationFailed);
            QSignalSpy authUrl(&core, &AppCore::lastFmAuthenticationUrlReady);
            core.startLastFmAuthentication(u"synthetic-key"_s, u"synthetic-secret"_s, ExtensionSecretBackend::Keyring);
            QTRY_COMPARE(authFailed.size(), 1);
            QVERIFY(authFailed.first().first().toString().contains(u"credential storage is unavailable"_s));
            QCOMPARE(authUrl.size(), 0);

            // Existing persistent item + volatile default: destination Probe rejects with VolatileDestination,
            // while an ordinary Get of that existing persistent item proceeds past the persistence check.
            fixture.persistentSlot = initialSlotKey;
            fixture.mode = FaultService::PersistentItemVolatileDefault;
            const int readsBeforeProbe = fixture.secretReadAttempts;
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Probe, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::VolatileDestination);
            QCOMPARE(fixture.secretReadAttempts, readsBeforeProbe);

            const auto probeValue = std::make_shared<QByteArray>();
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
                [probeResult, probeValue](SecretResult result, QByteArrayView value) {
                    *probeValue = value.toByteArray();
                    *probeResult = result;
                });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::Ok);
            QCOMPARE(*probeValue, fixture.persistentSecret);
            QCOMPARE(fixture.secretReadAttempts, readsBeforeProbe + 1);
            QCOMPARE(fixture.sessionsClosed, 1);

            // Existing item in the volatile session collection is still rejected on ordinary Get.
            fixture.mode = FaultService::VolatileItemVolatileDefault;
            const int readsBeforeVolatileItem = fixture.secretReadAttempts;
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::VolatileDestination);
            QCOMPARE(fixture.secretReadAttempts, readsBeforeVolatileItem);

            // Positive control: a persistent default collection reports Ok on an existing persistent item
            // and Missing when absent.
            fixture.mode = FaultService::PersistentItemPersistentDefault;
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Probe, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::Ok);

            fixture.mode = FaultService::PersistentDefault;
            probeResult->reset();
            core.scrobbleSecrets().requestScrobbler(ExtensionSecretBackend::Keyring, lastFmId, u"initial"_s,
                ExtensionSecrets::HostOperation::Get, {}, [] { return true; },
                [probeResult](SecretResult result, QByteArrayView) { *probeResult = result; });
            QTRY_VERIFY(probeResult->has_value());
            QCOMPARE(**probeResult, SecretResult::Missing);

            QVERIFY(f.runtime.shutdown());
        }

        // Seed an active Last.fm keyring route and verify Authorize again rotation probes a fresh slot
        // and rejects a volatile default collection before browser OAuth starts.
        {
            const QString libraryPath = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(u"data/library.sqlite"_s);
            const QString connName = u"volatile-rotation-seed"_s;
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connName);
                db.setDatabaseName(libraryPath);
                QVERIFY(db.open());
                QSqlQuery query(db);
                QVERIFY(query.exec(u"INSERT OR REPLACE INTO scrobbler_session_routes(id, backend, slot, account) "
                                   "VALUES('lastfm', 'keyring', 'initial', 'fixture')"_s));
            }
            QSqlDatabase::removeDatabase(connName);

            fixture.mode = FaultService::PersistentItemVolatileDefault;
            Fixture rotated;
            QVERIFY(rotated.start());
            auto &core = rotated.runtime.core();
            const QString existingKey = fixture.persistentSlot;
            QVERIFY(!existingKey.isEmpty());

            QSignalSpy authFailed(&core, &AppCore::lastFmAuthenticationFailed);
            QSignalSpy authUrl(&core, &AppCore::lastFmAuthenticationUrlReady);
            core.startLastFmAuthentication(u"synthetic-key"_s, u"synthetic-secret"_s, ExtensionSecretBackend::Keyring);
            QTRY_COMPARE(authFailed.size(), 1);
            QVERIFY(authFailed.first().first().toString().contains(u"credential storage is unavailable"_s));
            QCOMPARE(authUrl.size(), 0);
            QVERIFY(fixture.lastSearchedSlot != existingKey);

            QVERIFY(rotated.runtime.shutdown());
        }
    }

    // Failed disconnect and failed destination removal must restore the worker
    // permit for surviving enabled destinations without re-enabling disabled or
    // removed destinations.
    void hostFailedDisconnectAndRemovalRestorePermit()
    {
        class LoopbackScrobbleServer final : public QTcpServer {
        public:
            explicit LoopbackScrobbleServer(QObject *parent = nullptr) : QTcpServer(parent) {}
            QStringList paths;
            QStringList tokens;
            QString holdPrefix;
            QList<QPointer<QTcpSocket>> heldSockets;
            int countFor(const QString &prefix) const
            {
                int hits = 0;
                for (const auto &path : paths)
                    if (path.startsWith(prefix)) ++hits;
                return hits;
            }
            void releaseHeld(int httpStatus = 200, const QByteArray &body = R"({"status":"ok"})")
            {
                const auto sockets = std::exchange(heldSockets, {});
                const QByteArray statusLine = httpStatus == 200 ? QByteArrayLiteral("HTTP/1.1 200 OK")
                                                                : QByteArray("HTTP/1.1 ") + QByteArray::number(httpStatus) + " Error";
                for (const auto &socket : sockets) {
                    if (!socket) continue;
                    socket->write(statusLine + "\r\n"
                                  "Content-Type: application/json\r\n"
                                  "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                                  "Connection: close\r\n\r\n" + body);
                    socket->flush();
                    socket->disconnectFromHost();
                    socket->deleteLater();
                }
            }
        protected:
            void incomingConnection(qintptr handle) override
            {
                auto *socket = new QTcpSocket(this);
                socket->setSocketDescriptor(handle);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    const QByteArray head = buffer.left(headerEnd);
                    int contentLength = 0;
                    const auto lines = head.split('\n');
                    for (const auto &rawLine : lines) {
                        const auto line = rawLine.trimmed();
                        if (line.toLower().startsWith("content-length:"))
                            contentLength = line.mid(15).trimmed().toInt();
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) return;
                    const auto firstLine = lines.value(0).trimmed().split(' ');
                    QString path;
                    if (firstLine.value(0) == "POST") {
                        path = QString::fromUtf8(firstLine.value(1));
                        paths.append(path);
                        QString auth;
                        for (const auto &rawLine : lines) {
                            const auto line = rawLine.trimmed();
                            if (line.toLower().startsWith("authorization:"))
                                auth = QString::fromUtf8(line.mid(14).trimmed());
                        }
                        tokens.append(auth);
                    }
                    m_buffers.remove(socket);
                    if (!holdPrefix.isEmpty() && path.startsWith(holdPrefix)) {
                        heldSockets.append(socket);
                        return;
                    }
                    const QByteArray body(R"({"status":"ok"})");
                    socket->write("HTTP/1.1 200 OK\r\n"
                                  "Content-Type: application/json\r\n"
                                  "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
                                  "Connection: close\r\n\r\n" + body);
                    socket->flush();
                    socket->disconnectFromHost();
                    socket->deleteLater();
                });
            }
        private:
            QHash<QTcpSocket *, QByteArray> m_buffers;
        };

        LoopbackScrobbleServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost, 0));
        const auto endpoint = [&server](const QString &prefix) {
            return u"http://127.0.0.1:%1%2/1"_s.arg(server.serverPort()).arg(prefix);
        };

        FaultService fixture(u"synthetic-permit-restore"_s);
        QVERIFY(fixture.start());
        fixture.persistentSecret = QByteArrayLiteral("synthetic-permit-restore-token");
        fixture.mode = FaultService::PersistentItemPersistentDefault;

        QString activeId, disabledId, removedInFlightId, disabledInFlightId;
        {
            Fixture seed;
            QVERIFY(seed.start());
            auto &core = seed.runtime.core();
            setOffline(core, true);
            auto destinations = core.scrobbleDestinations();
            activeId = destinations.addCustom(u"Active"_s, endpoint(u"/active"_s), true);
            disabledId = destinations.addCustom(u"Disabled"_s, endpoint(u"/disabled"_s), false);
            removedInFlightId = destinations.addCustom(u"RemovedInFlight"_s, endpoint(u"/removed"_s), true);
            disabledInFlightId = destinations.addCustom(u"DisabledInFlight"_s, endpoint(u"/disabled-in-flight"_s), true);
            core.setScrobbleDestinations(destinations);
            QVERIFY(seed.runtime.shutdown());
        }

        // Route all four destinations to Keyring so FaultService answers Get with
        // Ok and Delete with Denied (prompt dismissed).
        {
            const QString libraryPath = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(u"data/library.sqlite"_s);
            const QString connName = u"permit-restore-seed"_s;
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connName);
                db.setDatabaseName(libraryPath);
                QVERIFY(db.open());
                QSqlQuery query(db);
                QVERIFY(query.prepare(u"INSERT OR REPLACE INTO scrobbler_session_routes(id, backend, slot, account) "
                                      "VALUES(?, 'keyring', 'initial', '')"_s));
                for (const auto &id : {activeId, disabledId, removedInFlightId, disabledInFlightId}) {
                    query.bindValue(0, id);
                    QVERIFY(query.exec());
                }
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        Fixture live;
        QVERIFY(live.start());
        auto &core = live.runtime.core();
        auto *history = core.listenHistory();
        QVERIFY(history);
        setOffline(core, false);

        // Baseline upload proves activeId is online and working.
        QVERIFY(history->recordListen(owedTrack(), 1700000100, {activeId}) > 0);
        core.listenBrainzHub()->uploadBacklog(activeId);
        QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
        QCOMPARE(server.countFor(u"/active/"_s), 1);

        // 1. Direct disconnectScrobbleCredential fails with Denied; worker permit
        // must be restored automatically so subsequent uploads succeed.
        {
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(activeId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, SecretResult::Denied);

            QVERIFY(history->recordListen(owedTrack(), 1700000110, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), 2);
        }

        // 2. removeScrobbleDestination hits Stage::CredentialFailed; after
        // clearing m_removingScrobblers, the surviving destination's permit must
        // be restored so pending listens drain without manual retry.
        {
            fixture.mode = FaultService::HoldDelete;
            const int deletesBefore = fixture.deletes;
            QSignalSpy removal(&core, &AppCore::scrobbleRemovalChanged);
            core.removeScrobbleDestination(activeId);
            QTRY_VERIFY(fixture.deletes == deletesBefore + 1 && !fixture.held.member().isEmpty());

            // Queue a listen while removal is held; it should drain once removal
            // fails at Stage::CredentialFailed and restores the permit.
            QVERIFY(history->recordListen(owedTrack(), 1700000120, {activeId}) > 0);
            QCOMPARE(history->pendingCount(activeId), 1);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))}));
            QTRY_VERIFY(removal.size() >= 2);
            const auto finalStatus = removal.last().at(1).value<ScrobbleRemovalStatus>();
            QCOMPARE(finalStatus.stage, ScrobbleRemovalStatus::Stage::CredentialFailed);
            QCOMPARE(finalStatus.credential, SecretResult::Denied);
            QVERIFY(core.scrobbleDestinations().find(activeId) != nullptr);

            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), 3);
        }

        // 3. A disabled destination must stay disabled after a failed disconnect.
        {
            QVERIFY(history->recordListen(owedTrack(), 1700000130, {disabledId}) > 0);
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(disabledId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, SecretResult::Denied);
            core.listenBrainzHub()->uploadBacklog(disabledId);
            QTest::qWait(250);
            QVERIFY(!core.scrobbleDestinations().find(disabledId)->enabled);
            QCOMPARE(history->pendingCount(disabledId), 1);
            QCOMPARE(server.countFor(u"/disabled/"_s), 0);
        }

        // 4. A destination removed while disconnect is in flight must not be
        // reconfigured or upload after the disconnect fails.
        {
            fixture.mode = FaultService::HoldDelete;
            const int deletesBefore = fixture.deletes;
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(removedInFlightId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(fixture.deletes == deletesBefore + 1 && !fixture.held.member().isEmpty());

            auto edited = core.scrobbleDestinations();
            edited.items.removeIf([&](const ScrobbleDestination &item) { return item.id == removedInFlightId; });
            core.setScrobbleDestinations(edited);
            QVERIFY(history->recordListen(owedTrack(), 1700000140, {removedInFlightId}) > 0);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))}));
            QTRY_VERIFY(disconnected->has_value());
            QVERIFY(**disconnected != SecretResult::Ok);
            core.listenBrainzHub()->uploadBacklog(removedInFlightId);
            QTest::qWait(250);
            QVERIFY(core.scrobbleDestinations().find(removedInFlightId) == nullptr);
            QCOMPARE(history->pendingCount(removedInFlightId), 1);
            QCOMPARE(server.countFor(u"/removed/"_s), 0);
        }

        // 5. A destination disabled while disconnect is in flight must remain
        // disabled and must not upload after the disconnect fails.
        {
            fixture.mode = FaultService::HoldDelete;
            const int deletesBefore = fixture.deletes;
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(disabledInFlightId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(fixture.deletes == deletesBefore + 1 && !fixture.held.member().isEmpty());

            auto edited = core.scrobbleDestinations();
            QVERIFY(edited.setEnabled(disabledInFlightId, false));
            core.setScrobbleDestinations(edited);
            QVERIFY(history->recordListen(owedTrack(), 1700000150, {disabledInFlightId}) > 0);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))}));
            QTRY_VERIFY(disconnected->has_value());
            QVERIFY(**disconnected != SecretResult::Ok);
            core.listenBrainzHub()->uploadBacklog(disabledInFlightId);
            QTest::qWait(250);
            QVERIFY(!core.scrobbleDestinations().find(disabledInFlightId)->enabled);
            QCOMPARE(history->pendingCount(disabledInFlightId), 1);
            QCOMPARE(server.countFor(u"/disabled-in-flight/"_s), 0);
        }

        // 6. A failed disconnect while an HTTP POST is awaiting its reply must
        // preserve the in-flight submission without issuing a duplicate POST,
        // and settle the listen once when the original reply arrives.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000160, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(activeId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, SecretResult::Denied);

            // Restoring the same route must not launch a second POST while the
            // first reply is still held.
            QTest::qWait(300);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
            QCOMPARE(history->pendingCount(activeId), 1);

            server.holdPrefix.clear();
            server.releaseHeld(200);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
        }

        // 6b. HTTP 200 arriving WHILE keyring Delete is held open, followed by
        // Delete denial, must settle the retained 200 once without a second POST.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000165, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            fixture.mode = FaultService::HoldDelete;
            const int deletesBefore = fixture.deletes;
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(activeId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(fixture.deletes == deletesBefore + 1 && !fixture.held.member().isEmpty());

            // Release HTTP 200 while Delete is still held open.
            server.holdPrefix.clear();
            server.releaseHeld(200);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(activeId), 1);

            // Now deny Delete: restoring the surviving route must settle the
            // retained HTTP 200 once with zero second POST.
            fixture.mode = FaultService::PersistentItemPersistentDefault;
            QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))}));
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, SecretResult::Denied);

            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QTest::qWait(250);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
        }

        // 6c. Switching uploads offline and back online while HTTP 200 is held
        // must keep tracking the live request and send zero duplicate POST.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000168, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            setOffline(core, true);
            setOffline(core, false);
            QTest::qWait(300);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
            QCOMPARE(history->pendingCount(activeId), 1);

            server.holdPrefix.clear();
            server.releaseHeld(200);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
        }

        // 6d. Toggling uploads offline and back online while keyring Delete is
        // held (Busy credential read) must preserve the in-flight submission
        // and settle the retained HTTP 200 once after Delete is denied.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000169, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            fixture.mode = FaultService::HoldDelete;
            const int deletesBefore = fixture.deletes;
            const auto disconnected = std::make_shared<std::optional<SecretResult>>();
            core.disconnectScrobbleCredential(activeId, [disconnected](SecretResult r) { *disconnected = r; });
            QTRY_VERIFY(fixture.deletes == deletesBefore + 1 && !fixture.held.member().isEmpty());

            setOffline(core, true);
            setOffline(core, false);
            QTest::qWait(150);

            server.holdPrefix.clear();
            server.releaseHeld(200);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(activeId), 1);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            QVERIFY(fixture.release({QVariant::fromValue(QDBusObjectPath(u"/org/freedesktop/secrets/prompt/fixture"_s))}));
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, SecretResult::Denied);

            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QTest::qWait(250);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
        }

        // 6e. Explicit credential retry ("Resume scrobbling") while a POST is
        // in flight on the same route must preserve the outstanding request
        // without issuing a duplicate POST.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000171, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            core.retryScrobbleCredential(activeId);
            QTest::qWait(300);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
            QCOMPARE(history->pendingCount(activeId), 1);

            server.holdPrefix.clear();
            server.releaseHeld(200);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);
        }

        // 7. An actual endpoint change invalidates the old in-flight submission
        // so its stale failure cannot disable the new route.
        {
            const int before = server.countFor(u"/active/"_s);
            server.holdPrefix = u"/active/"_s;
            QVERIFY(history->recordListen(owedTrack(), 1700000170, {activeId}) > 0);
            core.listenBrainzHub()->uploadBacklog(activeId);
            QTRY_COMPARE_WITH_TIMEOUT(server.heldSockets.size(), 1, 10000);
            QCOMPARE(server.countFor(u"/active/"_s), before + 1);

            server.holdPrefix.clear();
            auto moved = core.scrobbleDestinations();
            for (auto &item : moved.items) {
                if (item.id == activeId) item.apiRoot = endpoint(u"/active-moved"_s);
            }
            core.setScrobbleDestinations(moved);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(activeId), 0, 10000);
            QCOMPARE(server.countFor(u"/active-moved/"_s), 1);

            // Releasing a 401 on the superseded route must not disable activeId.
            server.releaseHeld(401, R"({"code":401,"error":"stale"})");
            QTest::qWait(250);
            QVERIFY(core.scrobbleDestinations().find(activeId)->enabled);
        }

        QVERIFY(live.runtime.shutdown());
    }

    // Ordinary profiles must not expose user session credentials through
    // CoreClient::scrobbleApplicationSetting and must advertise accurate
    // per-field fallback copy in the Last.fm drawer.
    void ordinaryLastFmDrawerPlaceholdersAndFrontendHygiene()
    {
        const QByteArray savedKey = qgetenv("LASTFM_API_KEY");
        const QByteArray savedSecret = qgetenv("LASTFM_SHARED_SECRET");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedKey.isNull()) qunsetenv("LASTFM_API_KEY");
            else qputenv("LASTFM_API_KEY", savedKey);
            if (savedSecret.isNull()) qunsetenv("LASTFM_SHARED_SECRET");
            else qputenv("LASTFM_SHARED_SECRET", savedSecret);
        });

        qputenv("LASTFM_API_KEY", "ordinary-env-lastfm-key");
        qputenv("LASTFM_SHARED_SECRET", "ordinary-env-lastfm-secret");

        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        auto *client = runtime.client();

        // Persist explicit editable Last.fm app credentials and user session secrets.
        QVERIFY(core.database()->setSetting(u"lastfm.apiKey"_s, u"ordinary-explicit-key"_s));
        QVERIFY(core.database()->setSetting(u"lastfm.sharedSecret"_s, u"ordinary-explicit-secret"_s));
        QVERIFY(core.database()->setSetting(u"lastfm.sessionKey"_s, u"ordinary-user-session-secret"_s));
        QVERIFY(core.database()->setSetting(u"listenbrainz.token"_s, u"ordinary-lb-user-token"_s));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            core.database()->settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
            QTRY_VERIFY(flushed->has_value() && **flushed);
        }

        // Frontend application-setting accessor must never expose user session credentials.
        QCOMPARE(client->scrobbleApplicationSetting(u"lastfm.apiKey"_s), u"ordinary-explicit-key"_s);
        QCOMPARE(client->scrobbleApplicationSetting(u"lastfm.sharedSecret"_s), u"ordinary-explicit-secret"_s);
        QVERIFY(client->scrobbleApplicationSetting(u"lastfm.sessionKey"_s).isEmpty());
        QVERIFY(client->scrobbleApplicationSetting(u"listenbrainz.token"_s).isEmpty());
        QCOMPARE(client->lastFmApplicationFallback(u"lastfm.apiKey"_s),
                 CoreClient::LastFmApplicationFallback::Environment);
        QCOMPARE(client->lastFmApplicationFallback(u"lastfm.sharedSecret"_s),
                 CoreClient::LastFmApplicationFallback::Environment);

        auto window = runtime.makeWindow();
        QVERIFY(window);
        auto *lastFmAction = menuAction(*window, u"Last.fm API settings…"_s);
        QVERIFY(lastFmAction);

        // 1. With explicit editable values AND env defaults on an ordinary profile,
        // placeholders must advertise environment fallback (not retained profile),
        // and clearing both fields must resolve to the environment pair.
        QString keyPlaceholderEnv;
        QString secretPlaceholderEnv;
        driveDialog(*window, [lastFmAction] { lastFmAction->trigger(); }, [&](QDialog &dialog) {
            auto *apiKey = dialog.findChild<QLineEdit *>(u"lastfm.apiKey"_s);
            auto *sharedSecret = dialog.findChild<QLineEdit *>(u"lastfm.sharedSecret"_s);
            QVERIFY(apiKey && sharedSecret);
            QCOMPARE(apiKey->text(), u"ordinary-explicit-key"_s);
            QCOMPARE(sharedSecret->text(), u"ordinary-explicit-secret"_s);
            keyPlaceholderEnv = apiKey->placeholderText();
            secretPlaceholderEnv = sharedSecret->placeholderText();
            apiKey->clear();
            sharedSecret->clear();
        });
        QCOMPARE(keyPlaceholderEnv, u"Using environment setting (leave blank)"_s);
        QCOMPARE(secretPlaceholderEnv, u"Using environment setting (leave blank)"_s);
        QVERIFY(!keyPlaceholderEnv.contains(QChar(0x2014)));
        QVERIFY(!secretPlaceholderEnv.contains(QChar(0x2014)));
        QCOMPARE(client->lastFmApplicationCredentials(),
                 (QPair<QString, QString>{u"ordinary-env-lastfm-key"_s, u"ordinary-env-lastfm-secret"_s}));

        // 2. With env defaults cleared (and empty build defaults), the drawer
        // must open expanded with required placeholders per field.
        qunsetenv("LASTFM_API_KEY");
        qunsetenv("LASTFM_SHARED_SECRET");
        QString keyPlaceholderNone;
        QString secretPlaceholderNone;
        bool drawerExpanded = false;
        driveDialog(*window, [lastFmAction] { lastFmAction->trigger(); }, [&](QDialog &dialog) {
            auto *apiKey = dialog.findChild<QLineEdit *>(u"lastfm.apiKey"_s);
            auto *sharedSecret = dialog.findChild<QLineEdit *>(u"lastfm.sharedSecret"_s);
            auto *toggle = dialog.findChild<QToolButton *>(u"lastfm.credentialsDrawerToggle"_s);
            QVERIFY(apiKey && sharedSecret && toggle);
            keyPlaceholderNone = apiKey->placeholderText();
            secretPlaceholderNone = sharedSecret->placeholderText();
            drawerExpanded = toggle->isChecked();
        });
        QCOMPARE(keyPlaceholderNone, u"Required: your Last.fm API key"_s);
        QCOMPARE(secretPlaceholderNone, u"Required: your Last.fm shared secret"_s);
        QVERIFY(drawerExpanded);
        QVERIFY(!keyPlaceholderNone.contains(QChar(0x2014)));
        QVERIFY(!secretPlaceholderNone.contains(QChar(0x2014)));

        window.reset();
        QVERIFY(runtime.shutdown());
    }

    // An ordinary profile with only LISTENBRAINZ_TOKEN active must display a
    // non-secret status in the credentials dialog and allow disconnecting to
    // suppress the environment fallback.
    void ordinaryEnvironmentOnlyListenBrainzDisconnectDialog()
    {
        const QByteArray savedToken = qgetenv("LISTENBRAINZ_TOKEN");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedToken.isNull()) qunsetenv("LISTENBRAINZ_TOKEN");
            else qputenv("LISTENBRAINZ_TOKEN", savedToken);
        });
        qputenv("LISTENBRAINZ_TOKEN", "synthetic-env-dialog-session");

        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY(runtime.start());
        auto &core = runtime.core();
        core.setScrobbleOffline(true);

        const auto dst = ScrobbleDestinationConfig::listenBrainzId();
        const auto destinations = core.scrobbleDestinations();
        const auto *lb = destinations.find(dst);
        QVERIFY(lb != nullptr);

        const auto uploadReadAvailable = [&]() {
            ScrobbleSessions reader(*core.database(), core.scrobbleSecrets(), core.databasePath());
            bool ok = false;
            reader.read(dst, [&](SecretResult r, QByteArrayView v) {
                ok = r == SecretResult::Ok && v == "synthetic-env-dialog-session";
            }, /*upload=*/true);
            return ok;
        };
        QVERIFY(uploadReadAvailable());

        auto window = runtime.makeWindow();
        QVERIFY(window);

        QString beforeStatus;
        QString promptText;
        QString afterStatus;
        bool beforeDisconnectEnabled = false;
        bool afterDisconnectDisabled = false;

        QTimer timer;
        timer.setSingleShot(true);
        QObject::connect(&timer, &QTimer::timeout, window.get(), [&] {
            QPointer<QDialog> dialog(qobject_cast<QDialog *>(QApplication::activeModalWidget()));
            if (!dialog) return;
            const auto close = qScopeGuard([dialog] { if (dialog && dialog->isVisible()) dialog->reject(); });
            auto *statusLabel = dialog->findChild<QLabel *>(u"scrobbleCredentialStatus"_s);
            auto *disconnectBtn = dialog->findChild<QPushButton *>(u"scrobbleDisconnect"_s);
            auto *resultLabel = dialog->findChild<QLabel *>(u"scrobbleCredentialResult"_s);
            if (!statusLabel || !disconnectBtn || !resultLabel) return;
            if (!QTest::qWaitFor([statusLabel, disconnectBtn] {
                return statusLabel->text().contains(u"LISTENBRAINZ_TOKEN"_s) && disconnectBtn->isEnabled();
            }, 6000)) return;
            beforeStatus = statusLabel->text();
            beforeDisconnectEnabled = disconnectBtn->isEnabled();

            QTimer confirmTimer;
            confirmTimer.setSingleShot(true);
            QObject::connect(&confirmTimer, &QTimer::timeout, dialog.data(), [&] {
                auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
                if (!box) return;
                promptText = box->text();
                if (auto *yes = box->button(QMessageBox::Yes)) yes->click();
            });
            confirmTimer.start(0);
            disconnectBtn->click();

            afterDisconnectDisabled = QTest::qWaitFor([statusLabel, disconnectBtn, resultLabel] {
                return resultLabel->text() == u"Disconnected."_s
                    && statusLabel->text() == u"No credential in this storage"_s
                    && !disconnectBtn->isEnabled();
            }, 6000);
            afterStatus = statusLabel->text();
        });
        timer.start(0);
        showScrobbleCredentials(*runtime.client(), window.get(), *lb);

        QVERIFY(beforeDisconnectEnabled);
        QVERIFY(afterDisconnectDisabled);
        QVERIFY(!beforeStatus.contains(u"synthetic-env-dialog-session"_s));
        QVERIFY(!beforeStatus.contains(QChar(0x2014)));
        QVERIFY(promptText.contains(u"ignore the environment token"_s));
        QVERIFY(!promptText.contains(QChar(0x2014)));
        QCOMPARE(afterStatus, u"No credential in this storage"_s);
        QVERIFY(!uploadReadAvailable());

        window.reset();
        QVERIFY(runtime.shutdown());
    }

    void confirmedOfflineDisconnectRetiresStaleHttpFailure()
    {
        class HoldingListenServer final : public QTcpServer {
        public:
            QStringList paths;
            QList<QPointer<QTcpSocket>> held;

            void releaseOne(int status, const QByteArray &body)
            {
                if (held.isEmpty()) return;
                QPointer<QTcpSocket> socket = held.takeFirst();
                if (!socket) return;
                const QByteArray statusLine = status == 200
                    ? QByteArrayLiteral("HTTP/1.1 200 OK")
                    : QByteArray("HTTP/1.1 ") + QByteArray::number(status) + " Error";
                socket->write(statusLine + "\r\nContent-Type: application/json\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
                socket->deleteLater();
            }

        protected:
            void incomingConnection(qintptr handle) override
            {
                auto *socket = new QTcpSocket(this);
                socket->setSocketDescriptor(handle);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    const QByteArray head = buffer.left(headerEnd);
                    int contentLength = 0;
                    const auto lines = head.split('\n');
                    for (const QByteArray &rawLine : lines) {
                        const QByteArray line = rawLine.trimmed();
                        if (line.toLower().startsWith("content-length:")) {
                            contentLength = line.mid(15).trimmed().toInt();
                        }
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) return;
                    const auto firstLine = lines.value(0).trimmed().split(' ');
                    if (firstLine.value(0) == "POST") {
                        paths.append(QString::fromUtf8(firstLine.value(1)));
                    }
                    m_buffers.remove(socket);
                    held.append(socket);
                });
            }

        private:
            QHash<QTcpSocket *, QByteArray> m_buffers;
        };

        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        core.setScrobbleOffline(true);

        HoldingListenServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        const QString apiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())).apiRoot;

        auto configs = core.scrobbleDestinations();
        const QString id = configs.addCustom(u"Offline disconnect fixture"_s, apiRoot, true);
        core.setScrobbleDestinations(configs);

        const auto connectSameToken = [&]() {
            const auto stored = std::make_shared<std::optional<SecretResult>>();
            core.storeScrobbleCredential(id, ExtensionSecretBackend::SessionMemory,
                                         ScrobbleSessions::secret(u"same-session-token"_s),
                                         [stored](SecretResult r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, SecretResult::Ok);
        };
        connectSameToken();

        auto *history = core.listenHistory();
        QVERIFY(history);
        QVERIFY(history->recordListen(owedTrack(), 1700000501, {id}) > 0);
        core.setScrobbleOffline(false);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QCOMPARE(server.paths.size(), 1);

        // Go offline, confirm disconnect while offline, release a 401 from the
        // original request, reconnect with the same token, and return online.
        core.setScrobbleOffline(true);
        QTest::qWait(100);
        const auto disconnected = std::make_shared<std::optional<SecretResult>>();
        core.disconnectScrobbleCredential(id, [disconnected](SecretResult r) { *disconnected = r; });
        QTRY_VERIFY(disconnected->has_value());
        QCOMPARE(**disconnected, SecretResult::Ok);

        server.releaseOne(401, R"({"code":401,"error":"old credential"})");
        QTest::qWait(100);

        connectSameToken();
        QVERIFY(core.scrobbleDestinations().find(id) != nullptr);
        QVERIFY(core.scrobbleDestinations().find(id)->enabled);
        core.setScrobbleOffline(false);

        QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
        QVERIFY(core.scrobbleDestinations().find(id)->enabled);

        server.releaseOne(200, R"({"status":"ok"})");
        QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(id), 0, 10000);
        QCOMPARE(history->sentCount(id), 1);
        QVERIFY(core.scrobbleDestinations().find(id)->enabled);

        QVERIFY(runtime.shutdown());
    }

    void removalHistoryFailureRetiresInFlightStaleHttp401()
    {
        class HoldingListenServer final : public QTcpServer {
        public:
            QStringList paths;
            QList<QPointer<QTcpSocket>> held;

            void releaseOne(int status, const QByteArray &body)
            {
                if (held.isEmpty()) return;
                QPointer<QTcpSocket> socket = held.takeFirst();
                if (!socket) return;
                const QByteArray statusLine = status == 200
                    ? QByteArrayLiteral("HTTP/1.1 200 OK")
                    : QByteArray("HTTP/1.1 ") + QByteArray::number(status) + " Error";
                socket->write(statusLine + "\r\nContent-Type: application/json\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
                socket->deleteLater();
            }

        protected:
            void incomingConnection(qintptr handle) override
            {
                auto *socket = new QTcpSocket(this);
                socket->setSocketDescriptor(handle);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    const QByteArray head = buffer.left(headerEnd);
                    int contentLength = 0;
                    const auto lines = head.split('\n');
                    for (const QByteArray &rawLine : lines) {
                        const QByteArray line = rawLine.trimmed();
                        if (line.toLower().startsWith("content-length:")) {
                            contentLength = line.mid(15).trimmed().toInt();
                        }
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) return;
                    const auto firstLine = lines.value(0).trimmed().split(' ');
                    if (firstLine.value(0) == "POST") {
                        paths.append(QString::fromUtf8(firstLine.value(1)));
                    }
                    m_buffers.remove(socket);
                    held.append(socket);
                });
            }

        private:
            QHash<QTcpSocket *, QByteArray> m_buffers;
        };

        for (const bool useAbortTrigger : {true, false}) {
            RuntimeHost host(RuntimeHost::Mode::Inline, [] { return new RuntimeTest::InertPlayback; });
            CoreClient client(host);
            QString startupError;
            bool stopped = false;
            bool clean = true;
            connect(&host, &RuntimeHost::startupFailed, &host,
                [&](const StartupStorage::Report &report) { startupError = report.summary(); });
            connect(&host, &RuntimeHost::stopped, &host, [&](bool c) {
                stopped = true;
                clean = c;
            });
            auto ensureStopped = qScopeGuard([&] {
                if (!stopped && !host.isStopping()) host.shutdown(std::chrono::milliseconds(10000));
                if (!stopped) Q_UNUSED(QTest::qWaitFor([&] { return stopped; }, 11000));
            });
            host.start(StoreGeneration::select());
            QVERIFY2(QTest::qWaitFor([&] { return client.isReady() || !startupError.isEmpty(); }, 10000)
                     && client.isReady(), qPrintable(startupError));
            {
                auto drained = std::make_shared<bool>(false);
                client.barrier(&client, [drained] { *drained = true; });
                QVERIFY(QTest::qWaitFor([drained] { return *drained; }, 10000));
            }
            auto &core = *host.inlineRuntime();
            core.setScrobbleOffline(true);

            HoldingListenServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            const QString apiRoot = ListenBrainzUrl::normalizeBase(
                QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())).apiRoot;

            auto configs = core.scrobbleDestinations();
            const QString id = configs.addCustom(u"Removal history failure fixture"_s, apiRoot, true);
            core.setScrobbleDestinations(configs);

            const auto connectSameToken = [&]() {
                const auto stored = std::make_shared<std::optional<SecretResult>>();
                core.storeScrobbleCredential(id, ExtensionSecretBackend::SessionMemory,
                                             ScrobbleSessions::secret(u"same-removal-token"_s),
                                             [stored](SecretResult r) { *stored = r; });
                QTRY_VERIFY(stored->has_value());
                QCOMPARE(**stored, SecretResult::Ok);
            };
            connectSameToken();

            auto *history = core.listenHistory();
            QVERIFY(history);
            QVERIFY(history->recordListen(owedTrack(), useAbortTrigger ? 1700000601 : 1700000602, {id}) > 0);
            core.setScrobbleOffline(false);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            QSignalSpy disabled(&core, &AppCore::scrobbleDestinationDisabled);
            QList<ScrobbleRemovalStatus> removalStages;
            connect(&core, &AppCore::scrobbleRemovalChanged, this, [&](const QString &changedId, ScrobbleRemovalStatus st) {
                if (changedId == id) removalStages.append(st);
            });

            core.setScrobbleOffline(true);
            QTest::qWait(100);

            const QString historyPath = core.listenHistoryPath();
            auto execHistorySql = [&](const QString &sql) {
                const QString conn = u"rem-hist-sql-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                bool ok = false;
                {
                    QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    db.setDatabaseName(historyPath);
                    if (db.open()) {
                        QSqlQuery q(db);
                        ok = q.exec(sql);
                        db.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return ok;
            };

            std::atomic<bool> lockAcquired{false};
            std::atomic<bool> releaseLock{false};
            std::thread lockThread;
            auto joinLock = qScopeGuard([&] {
                releaseLock.store(true);
                if (lockThread.joinable()) lockThread.join();
            });

            if (useAbortTrigger) {
                QVERIFY(execHistorySql(u"CREATE TRIGGER reject_removal_delete BEFORE DELETE ON listen_deliveries "
                                       "BEGIN SELECT RAISE(ABORT, 'history delete blocked'); END"_s));
            } else {
                lockThread = std::thread([&] {
                    const QString conn = u"rem-hist-lock-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    {
                        QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                        db.setDatabaseName(historyPath);
                        if (db.open()) {
                            QSqlQuery q(db);
                            if (q.exec(u"BEGIN IMMEDIATE"_s)) {
                                lockAcquired.store(true);
                                while (!releaseLock.load()) {
                                    QThread::msleep(20);
                                }
                                q.exec(u"ROLLBACK"_s);
                            }
                            db.close();
                        }
                    }
                    QSqlDatabase::removeDatabase(conn);
                });
                QTRY_VERIFY_WITH_TIMEOUT(lockAcquired.load(), 5000);
            }

            core.removeScrobbleDestination(id);
            QTRY_VERIFY_WITH_TIMEOUT(!removalStages.isEmpty()
                && removalStages.last().stage == ScrobbleRemovalStatus::Stage::HistoryFailed, 15000);

            const auto status = std::make_shared<std::optional<ScrobbleSessions::Status>>();
            core.scrobbleCredentialStatus(id, [status](ScrobbleSessions::Status s) { *status = s; });
            QTRY_VERIFY(status->has_value());
            QCOMPARE((*status)->result, SecretResult::Missing);

            if (useAbortTrigger) {
                QVERIFY(execHistorySql(u"DROP TRIGGER reject_removal_delete"_s));
            } else {
                releaseLock.store(true);
                lockThread.join();
            }

            // Release the stale 401 from the pre-removal request, reconnect the
            // same token, and return online; the replacement must stay enabled
            // and deliver cleanly.
            server.releaseOne(401, R"({"code":401,"error":"stale credential"})");
            QTest::qWait(100);

            connectSameToken();
            QVERIFY(core.scrobbleDestinations().find(id) != nullptr);
            QVERIFY(core.scrobbleDestinations().find(id)->enabled);
            core.setScrobbleOffline(false);

            QTRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(disabled.count(), 0);
            QVERIFY(core.scrobbleDestinations().find(id)->enabled);

            server.releaseOne(200, R"({"status":"ok"})");
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(id), 0, 10000);
            QCOMPARE(history->sentCount(id), 1);
            QCOMPARE(disabled.count(), 0);
            QVERIFY(core.scrobbleDestinations().find(id)->enabled);

            host.shutdown(std::chrono::milliseconds(10000));
            QVERIFY(QTest::qWaitFor([&] { return stopped; }, 11000));
            QVERIFY(!clean);
            ensureStopped.dismiss();
        }
    }

    void singleDestinationToggleViaSetScrobbleDestinationsPreservesInFlight()
    {
        class HoldingPostServer final : public QTcpServer {
        public:
            QStringList paths;
            QList<QPointer<QTcpSocket>> held;

            void releaseOne(int status, const QByteArray &contentType, const QByteArray &body)
            {
                if (held.isEmpty()) return;
                QPointer<QTcpSocket> socket = held.takeFirst();
                if (!socket) return;
                const QByteArray statusLine = status == 200
                    ? QByteArrayLiteral("HTTP/1.1 200 OK")
                    : QByteArray("HTTP/1.1 ") + QByteArray::number(status) + " Error";
                socket->write(statusLine + "\r\nContent-Type: " + contentType + "\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
                socket->deleteLater();
            }

        protected:
            void incomingConnection(qintptr handle) override
            {
                auto *socket = new QTcpSocket(this);
                socket->setSocketDescriptor(handle);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    const QByteArray head = buffer.left(headerEnd);
                    int contentLength = 0;
                    const auto lines = head.split('\n');
                    for (const QByteArray &rawLine : lines) {
                        const QByteArray line = rawLine.trimmed();
                        if (line.toLower().startsWith("content-length:")) {
                            contentLength = line.mid(15).trimmed().toInt();
                        }
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) return;
                    const auto firstLine = lines.value(0).trimmed().split(' ');
                    if (firstLine.value(0) == "POST") {
                        paths.append(QString::fromUtf8(firstLine.value(1)));
                    }
                    m_buffers.remove(socket);
                    held.append(socket);
                });
            }

        private:
            QHash<QTcpSocket *, QByteArray> m_buffers;
        };

        const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");
        const QByteArray okXml = QByteArrayLiteral(
            R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");

        NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        auto &core = runtime.core();
        core.setScrobbleOffline(true);

        // (a) ListenBrainz-compatible destination toggled off and on via setScrobbleDestinations.
        {
            HoldingPostServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            const QString apiRoot = ListenBrainzUrl::normalizeBase(
                QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort())).apiRoot;

            auto configs = core.scrobbleDestinations();
            const QString id = configs.addCustom(u"Toggle LB fixture"_s, apiRoot, true);
            core.setScrobbleDestinations(configs);

            const auto stored = std::make_shared<std::optional<SecretResult>>();
            core.storeScrobbleCredential(id, ExtensionSecretBackend::SessionMemory,
                                         ScrobbleSessions::secret(u"toggle-lb-token"_s),
                                         [stored](SecretResult r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, SecretResult::Ok);

            auto *history = core.listenHistory();
            QVERIFY(history);
            QVERIFY(history->recordListen(owedTrack(), 1700000951, {id}) > 0);
            core.setScrobbleOffline(false);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            auto disabled = core.scrobbleDestinations();
            QVERIFY(disabled.setEnabled(id, false));
            core.setScrobbleDestinations(disabled);
            QTest::qWait(80);

            auto reenabled = core.scrobbleDestinations();
            QVERIFY(reenabled.setEnabled(id, true));
            core.setScrobbleDestinations(reenabled);
            QTest::qWait(150);
            QCOMPARE(server.paths.size(), 1);

            server.releaseOne(200, "application/json", okJson);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(id), 0, 10000);
            QTest::qWait(100);
            QCOMPARE(server.paths.size(), 1);
            QCOMPARE(history->sentCount(id), 1);

            // Second listen: respond HTTP 200 while disabled, settle cleanly on re-enable.
            QVERIFY(history->recordListen(owedTrack(), 1700000952, {id}) > 0);
            core.listenBrainzHub()->uploadBacklog(id);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 2);

            core.setScrobbleDestinations(disabled);
            QTest::qWait(80);
            server.releaseOne(200, "application/json", okJson);
            QTest::qWait(120);
            QCOMPARE(history->pendingCount(id), 1);

            core.setScrobbleDestinations(reenabled);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(id), 0, 10000);
            QTest::qWait(100);
            QCOMPARE(server.paths.size(), 2);
            QCOMPARE(history->sentCount(id), 2);
        }

        // (b) Last.fm destination toggled off and on via setScrobbleDestinations.
        {
            core.setScrobbleOffline(true);
            HoldingPostServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            QVERIFY(QMetaObject::invokeMethod(
                core.lastFmScrobbler(), "setApiEndpoint", Qt::BlockingQueuedConnection,
                Q_ARG(QUrl, QUrl(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(server.serverPort())))));

            const QString lastFmId = ScrobbleDestinationConfig::lastFmId();
            QVERIFY(core.database()->setSetting(u"lastfm.apiKey"_s, u"toggle-api-key"_s));
            QVERIFY(core.database()->setSetting(u"lastfm.sharedSecret"_s, u"toggle-shared-secret"_s));
            QVERIFY(core.database()->setSetting(ScrobbleSessions::legacyKey(lastFmId), u"toggle-session-key"_s));

            auto enabled = core.scrobbleDestinations();
            QVERIFY(enabled.setEnabled(lastFmId, true));
            core.setScrobbleDestinations(enabled);

            auto *history = core.listenHistory();
            QVERIFY(history);
            QVERIFY(history->recordListen(owedTrack(), 1700000961, {lastFmId}) > 0);
            core.setScrobbleOffline(false);
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 1);

            auto disabled = core.scrobbleDestinations();
            QVERIFY(disabled.setEnabled(lastFmId, false));
            core.setScrobbleDestinations(disabled);
            QTest::qWait(80);

            core.setScrobbleDestinations(enabled);
            QTest::qWait(150);
            QCOMPARE(server.paths.size(), 1);

            server.releaseOne(200, "application/xml", okXml);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(lastFmId), 0, 10000);
            QTest::qWait(100);
            QCOMPARE(server.paths.size(), 1);
            QCOMPARE(history->sentCount(lastFmId), 1);

            // Second listen: respond HTTP 200 while disabled, settle cleanly on re-enable.
            QVERIFY(history->recordListen(owedTrack(), 1700000962, {lastFmId}) > 0);
            QVERIFY(QMetaObject::invokeMethod(core.lastFmScrobbler(), "uploadBacklog", Qt::QueuedConnection));
            QTRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1, 10000);
            QCOMPARE(server.paths.size(), 2);

            core.setScrobbleDestinations(disabled);
            QTest::qWait(80);
            server.releaseOne(200, "application/xml", okXml);
            QTest::qWait(120);
            QCOMPARE(history->pendingCount(lastFmId), 1);

            core.setScrobbleDestinations(enabled);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(lastFmId), 0, 10000);
            QTest::qWait(100);
            QCOMPARE(server.paths.size(), 2);
            QCOMPARE(history->sentCount(lastFmId), 2);
        }

        QVERIFY(runtime.shutdown());
    }

    void deniedKeyringReadPreservesInFlightReceiptAcrossBothScrobblers()
    {
        class HoldingPostServer final : public QTcpServer {
        public:
            QStringList paths;
            QStringList authorizations;
            QList<QPointer<QTcpSocket>> held;

            void releaseOne(int status, const QByteArray &contentType, const QByteArray &body)
            {
                if (held.isEmpty()) return;
                QPointer<QTcpSocket> socket = held.takeFirst();
                if (!socket) return;
                const QByteArray statusLine = status == 200
                    ? QByteArrayLiteral("HTTP/1.1 200 OK")
                    : QByteArray("HTTP/1.1 ") + QByteArray::number(status) + " Error";
                socket->write(statusLine + "\r\nContent-Type: " + contentType + "\r\nContent-Length: "
                              + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
                socket->deleteLater();
            }

        protected:
            void incomingConnection(qintptr handle) override
            {
                auto *socket = new QTcpSocket(this);
                socket->setSocketDescriptor(handle);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                    m_buffers[socket] += socket->readAll();
                    const QByteArray &buffer = m_buffers[socket];
                    const int headerEnd = buffer.indexOf("\r\n\r\n");
                    if (headerEnd < 0) return;
                    const QByteArray head = buffer.left(headerEnd);
                    int contentLength = 0;
                    const auto lines = head.split('\n');
                    QString auth;
                    for (const QByteArray &rawLine : lines) {
                        const QByteArray line = rawLine.trimmed();
                        if (line.toLower().startsWith("content-length:")) {
                            contentLength = line.mid(15).trimmed().toInt();
                        } else if (line.toLower().startsWith("authorization:")) {
                            auth = QString::fromUtf8(line.mid(14).trimmed());
                        }
                    }
                    if (buffer.size() < headerEnd + 4 + contentLength) return;
                    const auto firstLine = lines.value(0).trimmed().split(' ');
                    if (firstLine.value(0) == "POST") {
                        paths.append(QString::fromUtf8(firstLine.value(1)));
                        authorizations.append(auth);
                    }
                    m_buffers.remove(socket);
                    held.append(socket);
                });
            }

        private:
            QHash<QTcpSocket *, QByteArray> m_buffers;
        };

        const QByteArray okJson = QByteArrayLiteral(R"({"status":"ok"})");
        const QByteArray okXml = QByteArrayLiteral(
            R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");

        HoldingPostServer lbServer;
        QVERIFY(lbServer.listen(QHostAddress::LocalHost, 0));
        const QString lbApiRoot = ListenBrainzUrl::normalizeBase(
            QStringLiteral("http://127.0.0.1:%1/lb").arg(lbServer.serverPort())).apiRoot;

        HoldingPostServer lfmServer;
        QVERIFY(lfmServer.listen(QHostAddress::LocalHost, 0));
        const QUrl lfmEndpoint(QStringLiteral("http://127.0.0.1:%1/2.0/").arg(lfmServer.serverPort()));

        FaultService fixture(u"synthetic-denied-retry"_s);
        QVERIFY(fixture.start());
        fixture.persistentSecret = QByteArrayLiteral("synthetic-denied-retry-secret");
        fixture.mode = FaultService::PersistentItemPersistentDefault;

        QString customLbId;
        const QString lastFmId = ScrobbleDestinationConfig::lastFmId();
        {
            Fixture seed;
            QVERIFY(seed.start());
            auto &core = seed.runtime.core();
            setOffline(core, true);
            QVERIFY(core.database()->setSetting(u"lastfm.apiKey"_s, u"denied-retry-api-key"_s));
            QVERIFY(core.database()->setSetting(u"lastfm.sharedSecret"_s, u"denied-retry-shared-secret"_s));
            auto destinations = core.scrobbleDestinations();
            customLbId = destinations.addCustom(u"DeniedRetryLB"_s, lbApiRoot, true);
            QVERIFY(destinations.setEnabled(lastFmId, true));
            core.setScrobbleDestinations(destinations);
            QVERIFY(seed.runtime.shutdown());
        }

        {
            const QString libraryPath = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(u"data/library.sqlite"_s);
            const QString connName = u"denied-retry-seed"_s;
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, connName);
                db.setDatabaseName(libraryPath);
                QVERIFY(db.open());
                QSqlQuery query(db);
                QVERIFY(query.prepare(u"INSERT OR REPLACE INTO scrobbler_session_routes(id, backend, slot, account) "
                                      "VALUES(?, 'keyring', 'initial', '')"_s));
                for (const auto &id : {customLbId, lastFmId}) {
                    query.bindValue(0, id);
                    QVERIFY(query.exec());
                }
                db.close();
            }
            QSqlDatabase::removeDatabase(connName);
        }

        Fixture live;
        QVERIFY(live.start());
        auto &core = live.runtime.core();
        auto *history = core.listenHistory();
        QVERIFY(history);
        QVERIFY(QMetaObject::invokeMethod(
            core.lastFmScrobbler(), "setApiEndpoint", Qt::BlockingQueuedConnection, Q_ARG(QUrl, lfmEndpoint)));

        // (a) ListenBrainz: AccessDenied during retryScrobbleCredential must retain
        // the held HTTP 200 receipt, keep uploads paused while denied, and settle
        // once without issuing a duplicate POST when identical access returns.
        {
            QVERIFY(history->recordListen(owedTrack(), 1700001101, {customLbId}) > 0);
            setOffline(core, false);
            QTRY_COMPARE_WITH_TIMEOUT(lbServer.held.size(), 1, 10000);
            QCOMPARE(lbServer.paths.size(), 1);

            fixture.mode = FaultService::Denied;
            const int searchesBefore = fixture.searches;
            core.retryScrobbleCredential(customLbId);
            QTRY_VERIFY_WITH_TIMEOUT(fixture.searches >= searchesBefore + 1, 10000);
            QTest::qWait(150);

            lbServer.releaseOne(200, "application/json", okJson);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(customLbId), 1);
            QCOMPARE(lbServer.paths.size(), 1);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            core.retryScrobbleCredential(customLbId);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(customLbId), 0, 10000);
            QTest::qWait(250);
            QCOMPARE(lbServer.paths.size(), 1);
            QCOMPARE(history->sentCount(customLbId), 1);
        }

        // (b) Last.fm: AccessDenied during retryScrobbleCredential must retain the
        // held HTTP 200 receipt, keep uploads paused while denied, and settle once
        // without issuing a duplicate POST when identical access returns.
        {
            QVERIFY(history->recordListen(owedTrack(), 1700001102, {lastFmId}) > 0);
            QVERIFY(QMetaObject::invokeMethod(core.lastFmScrobbler(), "uploadBacklog", Qt::QueuedConnection));
            QTRY_COMPARE_WITH_TIMEOUT(lfmServer.held.size(), 1, 10000);
            QCOMPARE(lfmServer.paths.size(), 1);

            fixture.mode = FaultService::Denied;
            const int searchesBefore = fixture.searches;
            core.retryScrobbleCredential(lastFmId);
            QTRY_VERIFY_WITH_TIMEOUT(fixture.searches >= searchesBefore + 1, 10000);
            QTest::qWait(150);

            lfmServer.releaseOne(200, "application/xml", okXml);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(lastFmId), 1);
            QCOMPARE(lfmServer.paths.size(), 1);

            fixture.mode = FaultService::PersistentItemPersistentDefault;
            core.retryScrobbleCredential(lastFmId);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(lastFmId), 0, 10000);
            QTest::qWait(250);
            QCOMPARE(lfmServer.paths.size(), 1);
            QCOMPARE(history->sentCount(lastFmId), 1);
        }

        // (c) ListenBrainz: when access returns with a rotated credential, the old
        // route's retained receipt is retired instead of settling under the new route.
        {
            QVERIFY(history->recordListen(owedTrack(), 1700001103, {customLbId}) > 0);
            core.listenBrainzHub()->uploadBacklog(customLbId);
            QTRY_COMPARE_WITH_TIMEOUT(lbServer.held.size(), 1, 10000);
            QCOMPARE(lbServer.paths.size(), 2);

            fixture.mode = FaultService::Denied;
            const int searchesBefore = fixture.searches;
            core.retryScrobbleCredential(customLbId);
            QTRY_VERIFY_WITH_TIMEOUT(fixture.searches >= searchesBefore + 1, 10000);
            QTest::qWait(150);

            lbServer.releaseOne(200, "application/json", okJson);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(customLbId), 1);

            fixture.persistentSecret = QByteArrayLiteral("synthetic-denied-retry-rotated");
            fixture.mode = FaultService::PersistentItemPersistentDefault;
            core.retryScrobbleCredential(customLbId);
            QTRY_COMPARE_WITH_TIMEOUT(lbServer.held.size(), 1, 10000);
            QCOMPARE(lbServer.paths.size(), 3);
            QCOMPARE(lbServer.authorizations.last(), u"Token synthetic-denied-retry-rotated"_s);

            lbServer.releaseOne(200, "application/json", okJson);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(customLbId), 0, 10000);
            QCOMPARE(history->sentCount(customLbId), 2);
        }

        // (d) ListenBrainz: a confirmed Missing lookup retires the retained receipt
        // so restoring the old token later does not settle the retired submission.
        {
            QVERIFY(history->recordListen(owedTrack(), 1700001104, {customLbId}) > 0);
            core.listenBrainzHub()->uploadBacklog(customLbId);
            QTRY_COMPARE_WITH_TIMEOUT(lbServer.held.size(), 1, 10000);
            QCOMPARE(lbServer.paths.size(), 4);

            fixture.mode = FaultService::Denied;
            const int searchesBefore = fixture.searches;
            core.retryScrobbleCredential(customLbId);
            QTRY_VERIFY_WITH_TIMEOUT(fixture.searches >= searchesBefore + 1, 10000);
            QTest::qWait(150);

            lbServer.releaseOne(200, "application/json", okJson);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(customLbId), 1);

            // Confirmed Missing must retire the retained receipt.
            fixture.persistentSlot = u"nonexistent-slot"_s;
            fixture.mode = FaultService::PersistentItemPersistentDefault;
            const int missingSearches = fixture.searches;
            core.retryScrobbleCredential(customLbId);
            QTRY_VERIFY_WITH_TIMEOUT(fixture.searches >= missingSearches + 1, 10000);
            QTest::qWait(200);
            QCOMPARE(history->pendingCount(customLbId), 1);

            // Restoring the slot later starts a fresh POST because Missing retired the old receipt.
            fixture.persistentSlot.clear();
            core.retryScrobbleCredential(customLbId);
            QTRY_COMPARE_WITH_TIMEOUT(lbServer.held.size(), 1, 10000);
            QCOMPARE(lbServer.paths.size(), 5);
            lbServer.releaseOne(200, "application/json", okJson);
            QTRY_COMPARE_WITH_TIMEOUT(history->pendingCount(customLbId), 0, 10000);
            QCOMPARE(history->sentCount(customLbId), 3);
        }

        QVERIFY(live.runtime.shutdown());
    }

    // The prior process shut down after the storage and upstream failures.
    // Retired-account work and unacknowledged playback reports remain durable.
    void retainedAfterFaults()
    {
        Fixture f;
        QVERIFY(f.start());
        // Recovery also writes the interrupted ending for the retained start.
        QCOMPARE(f.status().outboxBacklog, 2);
        QVERIFY(std::ranges::any_of(f.status().connections, [](const auto &connection) {
            return connection.retired && connection.work.pending == 5 && connection.work.unknown == 2;
        }));
    }

private:
    int m_browserRequests = 0;
    void compete(QByteArrayView slot, const QString &name)
    {
        const QDir root(qEnvironmentVariable("MUZAITEN_STATE_ROOT"));
        ExtensionSecretVault::Opened opened{SecretResult::Busy, {}};
        QVERIFY(QTest::qWaitFor([&] {
            opened = openProbe(root.path());
            return opened.result != SecretResult::Busy;
        }));
        QCOMPARE(opened.result, SecretResult::Ok);
        QFile ready(root.filePath(name));
        QVERIFY(ready.open(QIODevice::WriteOnly));
        ready.close();
        QVERIFY(QTest::qWaitFor([&] { return root.exists(u"start"_s); }));
        SecretResult result = SecretResult::Busy;
        QByteArray output;
        QVERIFY(QTest::qWaitFor([&] {
            result = ExtensionSecretVault::access(root.path(), probeScope, opened.key, slot, SecretOperation::Put,
                "synthetic-credential-fixture-competing", output, [] { return true; });
            return result != SecretResult::Busy;
        }));
        QCOMPARE(result, SecretResult::Ok);
    }

};

QTEST_MAIN(ExtensionSecretsTest)
#include "test_extension_secrets.moc"
