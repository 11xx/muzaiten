#include "extensions/ExtensionSecretVault.h"
#include "native/BinaryStream.h"
#include "native/ScopeGuard.h"

#include <mutex>
#include <sodium.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utility>

namespace ExtensionSecretVault {
namespace {
using Operation = ExtensionSecrets::Operation;
using Result = ExtensionSecrets::Result;
constexpr char directory[] = "extension-credentials";
constexpr char filename[] = "vault";
constexpr QByteArrayView magic("MZVAULT\0", 8);
constexpr quint32 version = 1;
constexpr quint32 ops = 2;
constexpr quint32 memory = 64 * 1024 * 1024;
constexpr qsizetype scopeSize = 32;
constexpr qsizetype slotSize = 64;
constexpr qsizetype saltSize = crypto_pwhash_SALTBYTES;
constexpr qsizetype nonceSize = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr qsizetype keySize = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
constexpr qsizetype tagSize = crypto_aead_xchacha20poly1305_ietf_ABYTES;
constexpr qsizetype verifierSize = 32;
constexpr qsizetype confirmationKeySize = crypto_generichash_KEYBYTES;
constexpr qsizetype derivedSize = keySize + confirmationKeySize;
constexpr qsizetype prefixSize = magic.size() + 3 * sizeof(quint32) + scopeSize + saltSize;
constexpr qsizetype headerSize = prefixSize + verifierSize + nonceSize;
constexpr qsizetype maxSlots = 256;
constexpr qsizetype maxFile = headerSize + tagSize
    + maxSlots * (slotSize + sizeof(quint32) + ExtensionSecrets::maxValueBytes);
static_assert(ops == crypto_pwhash_OPSLIMIT_INTERACTIVE);
static_assert(memory == crypto_pwhash_MEMLIMIT_INTERACTIVE);

using Records = std::map<QByteArrayView, QByteArrayView>;

auto bytes(const char *data) { return reinterpret_cast<const unsigned char *>(data); }
auto bytes(char *data) { return reinterpret_cast<unsigned char *>(data); }

class Fd {
public:
    explicit Fd(int fd = -1) : number(fd) {}
    ~Fd() { if (number >= 0) ::close(number); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    void reset(int fd) { if (number >= 0) ::close(number); number = fd; }
    int get() const { return number; }
    explicit operator bool() const { return number >= 0; }

private:
    int number;
};

class Plaintext {
public:
    Plaintext() = default;
    ~Plaintext() { reset(); }
    Plaintext(const Plaintext &) = delete;
    Plaintext &operator=(const Plaintext &) = delete;

    bool allocate(qsizetype size)
    {
        reset();
        if (size < 0) return false;
        if (size == 0) return true;
        if (sodium_init() < 0) return false;
        ptr = static_cast<unsigned char *>(sodium_malloc(static_cast<size_t>(size)));
        if (!ptr) return false;
        len = size;
        return true;
    }

    void reset()
    {
        if (ptr) {
            sodium_free(ptr);
            ptr = nullptr;
        }
        len = 0;
    }

    unsigned char *raw() { return ptr; }
    const unsigned char *raw() const { return ptr; }
    qsizetype size() const { return len; }
    QByteArrayView view() const
    {
        return ptr ? QByteArrayView(reinterpret_cast<const char *>(ptr), len) : QByteArrayView();
    }

private:
    unsigned char *ptr = nullptr;
    qsizetype len = 0;
};

Result ioError(int code)
{
    switch (code) {
    case EACCES: case EPERM: return Result::Denied;
    case EROFS: return Result::ReadOnly;
    case ELOOP: case ENOTDIR: return Result::Damaged;
    case EWOULDBLOCK: return Result::Busy;
    default: return Result::Unavailable;
    }
}

bool sameEntry(int dir, const char *name, const struct stat &original)
{
    struct stat actual{};
    return fstatat(dir, name, &actual, AT_SYMLINK_NOFOLLOW) == 0
        && actual.st_dev == original.st_dev && actual.st_ino == original.st_ino;
}

Result readExactly(int fd, char *target, qsizetype size)
{
    qsizetype offset = 0;
    while (offset < size) {
        const auto n = ::read(fd, target + offset, size - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return ioError(errno);
        if (n == 0) return Result::Damaged;
        offset += n;
    }
    return Result::Ok;
}

Result headerResult(QByteArrayView header, QByteArrayView scope)
{
    if (header.first(magic.size()) != magic) return Result::Damaged;
    if (muzaiten::native::readBe32(header.data() + magic.size()) != version) return Result::Unsupported;
    if (muzaiten::native::readBe32(header.data() + magic.size() + 4) != ops
        || muzaiten::native::readBe32(header.data() + magic.size() + 8) != memory)
        return Result::Unsupported;
    if (header.sliced(prefixSize - saltSize - scopeSize, scopeSize) != scope) return Result::WrongProfile;
    return Result::Ok;
}

class Store {
public:
    Result open(const QString &path, bool create)
    {
        if (path.isEmpty() || !path.startsWith(u'/')) return Result::Unavailable;
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        parent.reset(::open("/", flags));
        if (!parent) return ioError(errno);
        for (const auto &part : path.split(u'/', Qt::SkipEmptyParts)) {
            if (part == u"." || part == u".." || part.contains(QChar::Null)) return Result::Damaged;
            const int next = openat(parent.get(), part.toUtf8().constData(), flags);
            if (next < 0) return errno == ENOENT && !create ? Result::Missing : ioError(errno);
            parent.reset(next);
        }
        struct stat state{};
        if (fstat(parent.get(), &state) != 0) return ioError(errno);
        if (state.st_uid != geteuid() || (state.st_mode & 0022) != 0) return Result::Denied;
        if (create && mkdirat(parent.get(), directory, 0700) != 0 && errno != EEXIST)
            return errno == EACCES && !(state.st_mode & S_IWUSR) ? Result::ReadOnly : ioError(errno);
        dir.reset(openat(parent.get(), directory, flags));
        if (!dir) return errno == ENOENT && !create ? Result::Missing : ioError(errno);
        if (fstat(dir.get(), &dirInfo) != 0) return ioError(errno);
        if (dirInfo.st_uid != geteuid() || (dirInfo.st_mode & 0077) != 0) return Result::Denied;
        if (flock(dir.get(), LOCK_EX | LOCK_NB) != 0) return ioError(errno);
        return sameEntry(parent.get(), directory, dirInfo) ? Result::Ok : Result::Unavailable;
    }

    Result lockedSlotStatus() const
    {
        struct stat info{};
        if (fstatat(dir.get(), filename, &info, AT_SYMLINK_NOFOLLOW) != 0)
            return errno == ENOENT ? Result::Missing : ioError(errno);
        return Result::Locked;
    }
    Result read(QByteArray &file, QByteArrayView scope)
    {
        Fd source(openat(dir.get(), filename, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        if (!source) return errno == ENOENT ? Result::Missing : ioError(errno);
        if (fstat(source.get(), &oldFile) != 0) return ioError(errno);
        if (!S_ISREG(oldFile.st_mode) || oldFile.st_nlink != 1) return Result::Damaged;
        if (oldFile.st_uid != geteuid() || (oldFile.st_mode & 0077) != 0) return Result::Denied;
        if (oldFile.st_size < headerSize + tagSize || oldFile.st_size > maxFile) return Result::Damaged;
        char header[headerSize];
        const auto headerRead = readExactly(source.get(), header, headerSize);
        if (headerRead != Result::Ok) return headerRead;
        const auto format = headerResult(QByteArrayView(header, headerSize), scope);
        if (format != Result::Ok) return format;

        file.resize(oldFile.st_size);
        std::memcpy(file.data(), header, headerSize);
        const auto bodyRead = readExactly(source.get(), file.data() + headerSize, file.size() - headerSize);
        if (bodyRead != Result::Ok) return bodyRead;
        char extra;
        ssize_t remaining;
        do { remaining = ::read(source.get(), &extra, 1); } while (remaining < 0 && errno == EINTR);
        if (remaining < 0) return ioError(errno);
        if (remaining != 0) return Result::Damaged;
        return sameEntry(dir.get(), filename, oldFile) ? Result::Ok : Result::Unavailable;
    }

    Result sync() const
    {
        if (fsync(dir.get()) != 0 || fsync(parent.get()) != 0) return ioError(errno);
        return Result::Ok;
    }

    Result publish(QByteArrayView file, bool create, const ExtensionSecrets::Active &current) const
    {
        struct statvfs filesystem{};
        if (fstatvfs(dir.get(), &filesystem) != 0) return ioError(errno);
        if ((filesystem.f_flag & ST_RDONLY) != 0 || !(dirInfo.st_mode & S_IWUSR)) return Result::ReadOnly;
        QByteArray random(16, Qt::Uninitialized);
        randombytes_buf(random.data(), random.size());
        const auto temp = QByteArray(".pending-") + random.toHex();
        Fd target(openat(dir.get(), temp.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!target) return ioError(errno);
        const auto result = write(target.get(), temp.constData(), file, create, current);
        unlinkat(dir.get(), temp.constData(), 0);
        return result;
    }

private:
    Result write(int target, const char *temp, QByteArrayView file, bool create,
                 const ExtensionSecrets::Active &current) const
    {
        qsizetype offset = 0;
        while (offset < file.size()) {
            const auto n = ::write(target, file.data() + offset, file.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n == 0 ? Result::Unavailable : ioError(errno);
            offset += n;
        }
        if (fsync(target) != 0) return ioError(errno);
        if (!current()) return Result::Cancelled;
        if (!sameEntry(parent.get(), directory, dirInfo)) return Result::Unavailable;
        if (create) {
            if (renameat2(dir.get(), temp, dir.get(), filename, RENAME_NOREPLACE) != 0)
                return errno == EEXIST ? Result::Conflict : ioError(errno);
        } else {
            if (!sameEntry(dir.get(), filename, oldFile)) return Result::Conflict;
            if (renameat(dir.get(), temp, dir.get(), filename) != 0) return ioError(errno);
        }
        return sync();
    }

    Fd parent, dir;
    struct stat dirInfo{}, oldFile{};
};

void appendNumber(QByteArray &buffer, quint32 number)
{
    const auto big = muzaiten::native::toBigEndian(number);
    buffer.append(reinterpret_cast<const char *>(&big), sizeof big);
}

QByteArray makePrefix(QByteArrayView scope)
{
    QByteArray prefix = magic.toByteArray();
    appendNumber(prefix, version);
    appendNumber(prefix, ops);
    appendNumber(prefix, memory);
    prefix.append(scope);
    prefix.resize(prefixSize);
    randombytes_buf(prefix.data() + prefixSize - saltSize, saltSize);
    return prefix;
}

bool parse(QByteArrayView plain, Records &records)
{
    while (!plain.isEmpty()) {
        if (plain.size() < slotSize + 4 || records.size() >= maxSlots) return false;
        const auto slot = plain.first(slotSize);
        const auto size = muzaiten::native::readBe32(plain.data() + slotSize);
        plain = plain.sliced(slotSize + 4);
        if (size == 0 || size > ExtensionSecrets::maxValueBytes || size > plain.size()) return false;
        const auto value = plain.first(size);
        if (!value.isValidUtf8() || !records.emplace(slot, value).second) return false;
        plain = plain.sliced(size);
    }
    return true;
}
}

class Key {
public:
    explicit Key(QByteArrayView header)
        : prefix(header.toByteArray()), data(static_cast<unsigned char *>(sodium_malloc(derivedSize))) {}
    ~Key() { sodium_free(data); }
    Key(const Key &) = delete;
    Key &operator=(const Key &) = delete;

    QByteArray verifier() const
    {
        const auto message = QByteArray("Muzaiten vault key confirmation v1:") + prefix;
        QByteArray result(verifierSize, Qt::Uninitialized);
        crypto_generichash(bytes(result.data()), result.size(), bytes(message.constData()), message.size(), data + keySize, confirmationKeySize);
        return result;
    }

    bool decrypt(QByteArrayView file, Plaintext &plain) const
    {
        if (file.first(prefixSize) != prefix) return false;
        const qsizetype plainLen = file.size() - headerSize - tagSize;
        if (!plain.allocate(plainLen)) return false;
        return crypto_aead_xchacha20poly1305_ietf_decrypt(
            plain.raw(), nullptr, nullptr, bytes(file.data() + headerSize), file.size() - headerSize,
            bytes(file.data()), headerSize, bytes(file.data() + headerSize - nonceSize), data) == 0;
    }

    QByteArray encrypt(const Records &records) const
    {
        qsizetype length = 0;
        for (const auto &[slot, value] : records) length += slot.size() + sizeof(quint32) + value.size();
        Plaintext plain;
        if (length > 0 && !plain.allocate(length)) return {};
        qsizetype offset = 0;
        for (const auto &[slot, value] : records) {
            std::memcpy(plain.raw() + offset, slot.data(), static_cast<size_t>(slot.size()));
            offset += slot.size();
            const quint32 bigSize = muzaiten::native::toBigEndian(static_cast<quint32>(value.size()));
            std::memcpy(plain.raw() + offset, &bigSize, sizeof bigSize);
            offset += sizeof bigSize;
            std::memcpy(plain.raw() + offset, value.data(), static_cast<size_t>(value.size()));
            offset += value.size();
        }

        QByteArray file = prefix + verifier();
        file.resize(headerSize + length + tagSize);
        auto *output = bytes(file.data());
        auto *nonce = output + headerSize - nonceSize;
        randombytes_buf(nonce, nonceSize);
        crypto_aead_xchacha20poly1305_ietf_encrypt(output + headerSize, nullptr,
            plain.raw(), length, output, headerSize, nullptr, nonce, data);
        return file;
    }

    const QByteArray prefix;
    unsigned char *const data;
};

Result lockedSlotStatus(const QString &stateRoot)
{
    Store store;
    const auto result = store.open(stateRoot, false);
    return result == Result::Ok ? store.lockedSlotStatus() : result;
}

Opened open(const QString &stateRoot, QByteArrayView scope, bool create, QByteArrayView passphrase,
            const ExtensionSecrets::Active &current)
{
    if (passphrase.isEmpty() || passphrase.size() > ExtensionSecrets::maxPassphraseBytes)
        return {Result::InvalidPassphrase, {}};
    if (sodium_init() < 0) return {Result::Unavailable, {}};
    Store store;
    const auto opened = store.open(stateRoot, create);
    if (opened != Result::Ok) return {opened, {}};
    QByteArray file;
    const auto read = store.read(file, scope);
    if (create && read == Result::Ok) return {Result::Conflict, {}};
    if (read != (create ? Result::Missing : Result::Ok)) return {read, {}};

    static std::mutex derivation;
    if (!derivation.try_lock()) return {Result::Busy, {}};
    const auto unlock = muzaiten::native::makeScopeGuard([] { derivation.unlock(); });
    if (!current()) return {Result::Cancelled, {}};

    const auto prefix = create ? makePrefix(scope) : QByteArrayView(file).first(prefixSize).toByteArray();
    auto key = std::make_shared<Key>(prefix);
    if (!key->data || crypto_pwhash(key->data, derivedSize, passphrase.data(), passphrase.size(),
        bytes(prefix.constData() + prefixSize - saltSize), ops, memory, crypto_pwhash_ALG_ARGON2ID13) != 0)
        return {Result::Unavailable, {}};
    if (!current()) return {Result::Cancelled, {}};

    if (create) {
        const auto encrypted = key->encrypt({});
        if (encrypted.isEmpty()) return {Result::Unavailable, {}};
        const auto saved = store.publish(encrypted, true, current);
        if (saved != Result::Ok) return {saved, {}};
    } else {
        const auto verifier = key->verifier();
        if (sodium_memcmp(verifier.constData(), file.constData() + prefixSize, verifierSize) != 0)
            return {Result::AuthenticationFailed, {}};
        Plaintext plain;
        Records records;
        if (!key->decrypt(file, plain) || !parse(plain.view(), records)) return {Result::Damaged, {}};
    }
    return {Result::Ok, std::move(key)};
}

namespace {
template<typename StoreOutput>
Result accessImpl(const QString &stateRoot, QByteArrayView scope, const Unlocked &key, QByteArrayView slot,
                  Operation operation, QByteArrayView value, StoreOutput &&storeOutput,
                  const ExtensionSecrets::Active &current)
{
    if (!current()) return Result::Cancelled;
    if (!key) return Result::Locked;
    Store store;
    const auto opened = store.open(stateRoot, false);
    if (opened != Result::Ok) return opened == Result::Missing ? Result::Damaged : opened;
    QByteArray file;
    const auto read = store.read(file, scope);
    if (read != Result::Ok) return read == Result::Missing ? Result::Damaged : read;
    Plaintext plain;
    Records records;
    if (!key->decrypt(file, plain) || !parse(plain.view(), records)) return Result::Damaged;
    const auto found = records.find(slot);

    switch (operation) {
    case Operation::Get:
        if (found == records.end()) return Result::Missing;
        storeOutput(found->second);
        return Result::Ok;
    case Operation::DeleteIfEqual:
        if (found != records.end() && found->second != value) return Result::Conflict;
        [[fallthrough]];
    case Operation::Delete:
        if (found == records.end()) return Result::Missing;
        records.erase(found);
        break;
    case Operation::PutIfMissing:
        if (found != records.end()) return found->second == value ? store.sync() : Result::Conflict;
        [[fallthrough]];
    case Operation::Put:
        if (found == records.end() && records.size() >= maxSlots) return Result::Busy;
        records.insert_or_assign(slot, value);
        break;
    }

    const auto encrypted = key->encrypt(records);
    if (encrypted.isEmpty()) return Result::Unavailable;
    return store.publish(encrypted, false, current);
}
}

Result access(const QString &stateRoot, QByteArrayView scope, const Unlocked &key, QByteArrayView slot,
              Operation operation, QByteArrayView value, QByteArray &output, const ExtensionSecrets::Active &current)
{
    return accessImpl(stateRoot, scope, key, slot, operation, value,
                      [&output](QByteArrayView found) { output = found.toByteArray(); }, current);
}

Result access(const QString &stateRoot, QByteArrayView scope, const Unlocked &key, QByteArrayView slot,
              Operation operation, QByteArrayView value, ExtensionSecrets::Value &output,
              const ExtensionSecrets::Active &current)
{
    return accessImpl(stateRoot, scope, key, slot, operation, value,
                      [&output](QByteArrayView found) {
                          output = found.isEmpty()
                              ? ExtensionSecrets::Value{}
                              : std::make_shared<ExtensionSecrets::Sensitive>(found);
                      }, current);
}
}
