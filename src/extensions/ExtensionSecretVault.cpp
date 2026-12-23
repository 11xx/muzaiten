#include "extensions/ExtensionSecretVault.h"
#include "native/BinaryStream.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"

#include <sodium.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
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
constexpr std::string_view magic("MZVAULT\0", 8);
constexpr std::uint32_t version = 1;
constexpr std::uint32_t ops = 2;
constexpr std::uint32_t memory = 64 * 1024 * 1024;
constexpr std::size_t scopeSize = 32;
constexpr std::size_t slotSize = 64;
constexpr std::size_t saltSize = crypto_pwhash_SALTBYTES;
constexpr std::size_t nonceSize = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
constexpr std::size_t keySize = crypto_aead_xchacha20poly1305_ietf_KEYBYTES;
constexpr std::size_t tagSize = crypto_aead_xchacha20poly1305_ietf_ABYTES;
constexpr std::size_t verifierSize = 32;
constexpr std::size_t confirmationKeySize = crypto_generichash_KEYBYTES;
constexpr std::size_t derivedSize = keySize + confirmationKeySize;
constexpr std::size_t prefixSize = magic.size() + 3 * sizeof(std::uint32_t) + scopeSize + saltSize;
constexpr std::size_t headerSize = prefixSize + verifierSize + nonceSize;
constexpr std::size_t maxSlots = 256;
constexpr std::size_t maxFile = headerSize + tagSize
    + maxSlots * (slotSize + sizeof(std::uint32_t) + ExtensionSecrets::maxValueBytes);
static_assert(ops == crypto_pwhash_OPSLIMIT_INTERACTIVE);
static_assert(memory == crypto_pwhash_MEMLIMIT_INTERACTIVE);

using Records = std::map<std::string_view, std::string_view>;

auto bytes(const char *data) { return reinterpret_cast<const unsigned char *>(data); }
auto bytes(char *data) { return reinterpret_cast<unsigned char *>(data); }

std::string toLowerHex(const unsigned char *data, std::size_t size)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(kHex[(data[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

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

    bool allocate(std::size_t size)
    {
        reset();
        if (size == 0) return true;
        if (sodium_init() < 0) return false;
        ptr = static_cast<unsigned char *>(sodium_malloc(size));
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
    std::size_t size() const { return len; }
    std::string_view view() const
    {
        return ptr ? std::string_view(reinterpret_cast<const char *>(ptr), len) : std::string_view{};
    }

private:
    unsigned char *ptr = nullptr;
    std::size_t len = 0;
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

Result readExactly(int fd, char *target, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size) {
        const auto n = ::read(fd, target + offset, size - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return ioError(errno);
        if (n == 0) return Result::Damaged;
        offset += static_cast<std::size_t>(n);
    }
    return Result::Ok;
}

Result headerResult(std::string_view header, std::string_view scope)
{
    if (header.substr(0, magic.size()) != magic) return Result::Damaged;
    if (muzaiten::native::readBe32(header.data() + magic.size()) != version) return Result::Unsupported;
    if (muzaiten::native::readBe32(header.data() + magic.size() + 4) != ops
        || muzaiten::native::readBe32(header.data() + magic.size() + 8) != memory)
        return Result::Unsupported;
    if (header.substr(prefixSize - saltSize - scopeSize, scopeSize) != scope) return Result::WrongProfile;
    return Result::Ok;
}

class Store {
public:
    Result open(const std::string &path, bool create)
    {
        if (path.empty() || path.front() != '/') return Result::Unavailable;
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        parent.reset(::open("/", flags));
        if (!parent) return ioError(errno);
        for (const std::string_view part : muzaiten::native::split(path, '/', false)) {
            if (part == "." || part == ".." || part.find('\0') != std::string_view::npos) return Result::Damaged;
            const std::string partStr(part);
            const int next = openat(parent.get(), partStr.c_str(), flags);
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
    Result read(std::string &file, std::string_view scope)
    {
        Fd source(openat(dir.get(), filename, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        if (!source) return errno == ENOENT ? Result::Missing : ioError(errno);
        if (fstat(source.get(), &oldFile) != 0) return ioError(errno);
        if (!S_ISREG(oldFile.st_mode) || oldFile.st_nlink != 1) return Result::Damaged;
        if (oldFile.st_uid != geteuid() || (oldFile.st_mode & 0077) != 0) return Result::Denied;
        if (oldFile.st_size < static_cast<off_t>(headerSize + tagSize)
            || static_cast<std::size_t>(oldFile.st_size) > maxFile) return Result::Damaged;
        char header[headerSize];
        const auto headerRead = readExactly(source.get(), header, headerSize);
        if (headerRead != Result::Ok) return headerRead;
        const auto format = headerResult(std::string_view(header, headerSize), scope);
        if (format != Result::Ok) return format;

        file.resize(static_cast<std::size_t>(oldFile.st_size));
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

    Result publish(std::string_view file, bool create, const ExtensionSecrets::Active &current) const
    {
        struct statvfs filesystem{};
        if (fstatvfs(dir.get(), &filesystem) != 0) return ioError(errno);
        if ((filesystem.f_flag & ST_RDONLY) != 0 || !(dirInfo.st_mode & S_IWUSR)) return Result::ReadOnly;
        unsigned char random[16];
        randombytes_buf(random, sizeof random);
        const std::string temp = ".pending-" + toLowerHex(random, sizeof random);
        Fd target(openat(dir.get(), temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!target) return ioError(errno);
        const auto result = write(target.get(), temp.c_str(), file, create, current);
        unlinkat(dir.get(), temp.c_str(), 0);
        return result;
    }

private:
    Result write(int target, const char *temp, std::string_view file, bool create,
                 const ExtensionSecrets::Active &current) const
    {
        std::size_t offset = 0;
        while (offset < file.size()) {
            const auto n = ::write(target, file.data() + offset, file.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n == 0 ? Result::Unavailable : ioError(errno);
            offset += static_cast<std::size_t>(n);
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

void appendNumber(std::string &buffer, std::uint32_t number)
{
    const auto big = muzaiten::native::toBigEndian(number);
    buffer.append(reinterpret_cast<const char *>(&big), sizeof big);
}

std::string makePrefix(std::string_view scope)
{
    std::string prefix(magic);
    appendNumber(prefix, version);
    appendNumber(prefix, ops);
    appendNumber(prefix, memory);
    prefix.append(scope);
    prefix.resize(prefixSize);
    randombytes_buf(prefix.data() + prefixSize - saltSize, saltSize);
    return prefix;
}

bool parse(std::string_view plain, Records &records)
{
    while (!plain.empty()) {
        if (plain.size() < slotSize + 4 || records.size() >= maxSlots) return false;
        const auto slot = plain.substr(0, slotSize);
        const auto size = muzaiten::native::readBe32(plain.data() + slotSize);
        plain = plain.substr(slotSize + 4);
        if (size == 0 || size > ExtensionSecrets::maxValueBytes || size > plain.size()) return false;
        const auto value = plain.substr(0, size);
        if (!muzaiten::native::isValidUtf8(value) || !records.emplace(slot, value).second) return false;
        plain = plain.substr(size);
    }
    return true;
}
}

class Key {
public:
    explicit Key(std::string_view header)
        : prefix(header), data(static_cast<unsigned char *>(sodium_malloc(derivedSize))) {}
    ~Key() { sodium_free(data); }
    Key(const Key &) = delete;
    Key &operator=(const Key &) = delete;

    std::string verifier() const
    {
        const std::string message = "Muzaiten vault key confirmation v1:" + prefix;
        std::string result(verifierSize, '\0');
        crypto_generichash(bytes(result.data()), result.size(), bytes(message.data()), message.size(),
                           data + keySize, confirmationKeySize);
        return result;
    }

    bool decrypt(std::string_view file, Plaintext &plain) const
    {
        if (file.substr(0, prefixSize) != prefix) return false;
        const std::size_t plainLen = file.size() - headerSize - tagSize;
        if (!plain.allocate(plainLen)) return false;
        return crypto_aead_xchacha20poly1305_ietf_decrypt(
            plain.raw(), nullptr, nullptr, bytes(file.data() + headerSize), file.size() - headerSize,
            bytes(file.data()), headerSize, bytes(file.data() + headerSize - nonceSize), data) == 0;
    }

    std::string encrypt(const Records &records) const
    {
        std::size_t length = 0;
        for (const auto &[slot, value] : records) length += slot.size() + sizeof(std::uint32_t) + value.size();
        Plaintext plain;
        if (length > 0 && !plain.allocate(length)) return {};
        std::size_t offset = 0;
        for (const auto &[slot, value] : records) {
            std::memcpy(plain.raw() + offset, slot.data(), slot.size());
            offset += slot.size();
            const std::uint32_t bigSize = muzaiten::native::toBigEndian(static_cast<std::uint32_t>(value.size()));
            std::memcpy(plain.raw() + offset, &bigSize, sizeof bigSize);
            offset += sizeof bigSize;
            std::memcpy(plain.raw() + offset, value.data(), value.size());
            offset += value.size();
        }

        std::string file = prefix + verifier();
        file.resize(headerSize + length + tagSize);
        auto *output = bytes(file.data());
        auto *nonce = output + headerSize - nonceSize;
        randombytes_buf(nonce, nonceSize);
        crypto_aead_xchacha20poly1305_ietf_encrypt(output + headerSize, nullptr,
            plain.raw(), length, output, headerSize, nullptr, nonce, data);
        return file;
    }

    const std::string prefix;
    unsigned char *const data;
};

Result lockedSlotStatus(const std::string &stateRoot)
{
    Store store;
    const auto result = store.open(stateRoot, false);
    return result == Result::Ok ? store.lockedSlotStatus() : result;
}

Opened open(const std::string &stateRoot, std::string_view scope, bool create, std::string_view passphrase,
            const ExtensionSecrets::Active &current)
{
    if (passphrase.empty() || passphrase.size() > ExtensionSecrets::maxPassphraseBytes)
        return {Result::InvalidPassphrase, {}};
    if (sodium_init() < 0) return {Result::Unavailable, {}};
    Store store;
    const auto opened = store.open(stateRoot, create);
    if (opened != Result::Ok) return {opened, {}};
    std::string file;
    const auto read = store.read(file, scope);
    if (create && read == Result::Ok) return {Result::Conflict, {}};
    if (read != (create ? Result::Missing : Result::Ok)) return {read, {}};

    static std::mutex derivation;
    if (!derivation.try_lock()) return {Result::Busy, {}};
    const auto unlock = muzaiten::native::makeScopeGuard([] { derivation.unlock(); });
    if (!current()) return {Result::Cancelled, {}};

    const std::string prefix = create ? makePrefix(scope) : file.substr(0, prefixSize);
    auto key = std::make_shared<Key>(prefix);
    if (!key->data || crypto_pwhash(key->data, derivedSize, passphrase.data(), passphrase.size(),
        bytes(prefix.data() + prefixSize - saltSize), ops, memory, crypto_pwhash_ALG_ARGON2ID13) != 0)
        return {Result::Unavailable, {}};
    if (!current()) return {Result::Cancelled, {}};

    if (create) {
        const auto encrypted = key->encrypt({});
        if (encrypted.empty()) return {Result::Unavailable, {}};
        const auto saved = store.publish(encrypted, true, current);
        if (saved != Result::Ok) return {saved, {}};
    } else {
        const auto verifier = key->verifier();
        if (sodium_memcmp(verifier.data(), file.data() + prefixSize, verifierSize) != 0)
            return {Result::AuthenticationFailed, {}};
        Plaintext plain;
        Records records;
        if (!key->decrypt(file, plain) || !parse(plain.view(), records)) return {Result::Damaged, {}};
    }
    return {Result::Ok, std::move(key)};
}

namespace {
template<typename StoreOutput>
Result accessImpl(const std::string &stateRoot, std::string_view scope, const Unlocked &key, std::string_view slot,
                  Operation operation, std::string_view value, StoreOutput &&storeOutput,
                  const ExtensionSecrets::Active &current)
{
    if (!current()) return Result::Cancelled;
    if (!key) return Result::Locked;
    Store store;
    const auto opened = store.open(stateRoot, false);
    if (opened != Result::Ok) return opened == Result::Missing ? Result::Damaged : opened;
    std::string file;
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
    if (encrypted.empty()) return Result::Unavailable;
    return store.publish(encrypted, false, current);
}
}

Result access(const std::string &stateRoot, std::string_view scope, const Unlocked &key, std::string_view slot,
              Operation operation, std::string_view value, std::string &output,
              const ExtensionSecrets::Active &current)
{
    return accessImpl(stateRoot, scope, key, slot, operation, value,
                      [&output](std::string_view found) { output.assign(found.data(), found.size()); }, current);
}

Result access(const std::string &stateRoot, std::string_view scope, const Unlocked &key, std::string_view slot,
              Operation operation, std::string_view value, ExtensionSecrets::Value &output,
              const ExtensionSecrets::Active &current)
{
    return accessImpl(stateRoot, scope, key, slot, operation, value,
                      [&output](std::string_view found) {
                          output = found.empty()
                              ? ExtensionSecrets::Value{}
                              : std::make_shared<ExtensionSecrets::Sensitive>(found);
                      }, current);
}
}
