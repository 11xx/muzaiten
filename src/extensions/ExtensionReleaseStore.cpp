#include "extensions/ExtensionReleaseStore.h"
#include "extensions/ExtensionReleaseWorkerEmbed.h"
#include "core/Version.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/ThreadPool.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace {
struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int value = -1) : fd(value) {}
    ~ScopedFd()
    {
        if (fd >= 0) ::close(fd);
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        if (this != &other) {
            if (fd >= 0) ::close(fd);
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    bool valid() const { return fd >= 0; }
};

constexpr bool isAsciiAlpha(char c) noexcept
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

constexpr bool isAsciiDigit(char c) noexcept
{
    return c >= '0' && c <= '9';
}

constexpr bool isLowerAlnum(char c) noexcept
{
    return (c >= 'a' && c <= 'z') || isAsciiDigit(c);
}

constexpr bool isLowerHex(char c) noexcept
{
    return isAsciiDigit(c) || (c >= 'a' && c <= 'f');
}

bool isValidIdentifier(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64 || !isLowerAlnum(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isLowerAlnum(c) && c != '.' && c != '-') return false;
    }
    return true;
}

bool isValidVersionDir(std::string_view s) noexcept
{
    // \A[0-9.]{1,40}-[0-9a-f]{32}\z
    const std::size_t dash = s.rfind('-');
    if (dash == std::string_view::npos || dash < 1 || dash > 40 || s.size() - dash - 1 != 32) return false;
    for (std::size_t i = 0; i < dash; ++i) {
        const char c = s[i];
        if (!isAsciiDigit(c) && c != '.') return false;
    }
    for (std::size_t i = dash + 1; i < s.size(); ++i) {
        if (!isLowerHex(s[i])) return false;
    }
    return true;
}

bool isLowerHex64(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (const char c : s) {
        if (!isLowerHex(c)) return false;
    }
    return true;
}

bool validSafeRelativePath(std::string_view path)
{
    if (path.empty() || path.size() > 220) return false;
    const auto parts = muzaiten::native::split(path, '/', true);
    for (const auto part : parts) {
        if (part.empty() || part.size() > 120) return false;
        const char first = part[0];
        if (!isAsciiAlpha(first) && !isAsciiDigit(first) && first != '_') return false;
        for (std::size_t i = 1; i < part.size(); ++i) {
            const char c = part[i];
            if (!isAsciiAlpha(c) && !isAsciiDigit(c) && c != '.' && c != '_' && c != '+' && c != '-') {
                return false;
            }
        }
    }
    return true;
}

bool readRegularFd(int fd, std::int64_t maxBytes, bool allowEmpty, std::string &out)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;
    out.clear();
    out.reserve(static_cast<std::size_t>(st.st_size));
    std::array<char, 16384> buf{};
    std::int64_t total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        total += n;
        if (total > maxBytes) return false;
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return allowEmpty || total > 0;
}

struct ManagedDigestEntry {
    off_t size = 0;
    timespec mtim{};
    timespec ctim{};
    std::int64_t recordedWallNs = 0;
    std::string hexDigest;
};

std::int64_t realtimeNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t timespecToNs(const timespec &ts)
{
    return static_cast<std::int64_t>(ts.tv_sec) * 1000000000LL + static_cast<std::int64_t>(ts.tv_nsec);
}

bool managedStatMatches(const ManagedDigestEntry &entry, const struct stat &st)
{
    constexpr std::int64_t kRacyThresholdNs = 20LL * 1000 * 1000;
    const std::int64_t latestTouchNs = std::max(timespecToNs(st.st_mtim), timespecToNs(st.st_ctim));
    if (entry.recordedWallNs - latestTouchNs < kRacyThresholdNs) return false;
    return entry.size == st.st_size
        && entry.mtim.tv_sec == st.st_mtim.tv_sec && entry.mtim.tv_nsec == st.st_mtim.tv_nsec
        && entry.ctim.tv_sec == st.st_ctim.tv_sec && entry.ctim.tv_nsec == st.st_ctim.tv_nsec;
}

bool hashRegularFd(int fd, std::int64_t maxBytes, std::string &hexDigest)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;

    const std::pair<std::uint64_t, std::uint64_t> key{
        static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino)};
    static std::mutex cacheMutex;
    static std::map<std::pair<std::uint64_t, std::uint64_t>, ManagedDigestEntry> cache;
    static std::deque<std::pair<std::uint64_t, std::uint64_t>> order;
    {
        std::scoped_lock lock(cacheMutex);
        if (const auto it = cache.find(key); it != cache.end() && managedStatMatches(it->second, st)) {
            hexDigest = it->second.hexDigest;
            return true;
        }
    }

    muzaiten::native::Sha256Hasher hash;
    std::array<char, 65536> buf{};
    std::int64_t total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        total += n;
        if (total > maxBytes) return false;
        hash.update(std::string_view(buf.data(), static_cast<size_t>(n)));
    }
    struct stat after {};
    const bool stable = ::fstat(fd, &after) == 0 && after.st_dev == st.st_dev && after.st_ino == st.st_ino
        && after.st_size == st.st_size && after.st_mtim.tv_sec == st.st_mtim.tv_sec
        && after.st_mtim.tv_nsec == st.st_mtim.tv_nsec && after.st_ctim.tv_sec == st.st_ctim.tv_sec
        && after.st_ctim.tv_nsec == st.st_ctim.tv_nsec;
    hexDigest = hash.finalizeHex();
    if (stable) {
        const std::int64_t nowNs = realtimeNowNs();
        std::scoped_lock lock(cacheMutex);
        if (!cache.contains(key)) {
            if (order.size() >= 1024) {
                cache.erase(order.front());
                order.pop_front();
            }
            order.push_back(key);
        }
        cache[key] = ManagedDigestEntry{after.st_size, after.st_mtim, after.st_ctim, nowNs, hexDigest};
    }
    return true;
}

bool verifyDirectoryTreeContainsOnlyExpected(int dirFd, const std::string &prefix,
                                             const std::unordered_set<std::string> &expectedFiles,
                                             const std::unordered_set<std::string> &expectedDirs,
                                             int depth, int &entryCount, int maxEntries)
{
    if (depth > 16) return false;
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) return false;
    DIR *dir = ::fdopendir(dupFd);
    if (!dir) {
        ::close(dupFd);
        return false;
    }
    bool ok = true;
    for (;;) {
        errno = 0;
        const struct dirent *ent = ::readdir(dir);
        if (!ent) {
            if (errno != 0) ok = false;
            break;
        }
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (++entryCount > maxEntries) { ok = false; break; }
        const std::string name(ent->d_name);
        const std::string rel = prefix.empty() ? name : (prefix + '/' + name);
        struct stat st {};
        if (::fstatat(dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) { ok = false; break; }
        if (S_ISDIR(st.st_mode)) {
            if (!expectedDirs.contains(rel)) { ok = false; break; }
            ScopedFd subDir(::openat(dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!subDir.valid()
                || !verifyDirectoryTreeContainsOnlyExpected(subDir.fd, rel, expectedFiles, expectedDirs,
                                                            depth + 1, entryCount, maxEntries)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (prefix == ".release") {
                if (name != "metadata.json" && name != "metadata.sig" && name != "publisher.gpg") {
                    ok = false;
                    break;
                }
            } else if (!expectedFiles.contains(rel)) {
                ok = false;
                break;
            }
        } else {
            ok = false;
            break;
        }
    }
    ::closedir(dir);
    return ok;
}

std::string canonicalString(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    return ec ? std::string{} : canon.string();
}

// The user may keep the data folder behind a link. Links below the root stay refused.
std::string resolvedRoot(const std::string &root)
{
    if (root.empty()) return root;
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(root, ec);
    return ec ? root : resolved.string();
}

#ifdef MUZAITEN_RELEASE_FIXTURES
std::string envString(const char *name)
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string{};
}
#endif
} // namespace

ExtensionReleaseStore::~ExtensionReleaseStore()
{
    cancelDownload();
}

ExtensionReleaseStore::ExtensionReleaseStore(std::string root)
    : m_root(resolvedRoot(root)), m_records(std::make_unique<muzaiten::native::Json>(muzaiten::native::Json::object()))
{
    if (m_root.empty()) return;
    std::error_code ec;
    const std::filesystem::path rootFs(m_root);
    if (!std::filesystem::is_directory(rootFs, ec) || ec) return;
    for (const auto &entry : std::filesystem::directory_iterator(rootFs, ec)) {
        if (ec) break;
        std::error_code dirEc;
        if (!entry.is_directory(dirEc) || dirEc) continue;
        const std::string id = entry.path().filename().string();
        const auto activePath = entry.path() / "active.json";
        std::error_code existsEc;
        if (!std::filesystem::exists(activePath, existsEc) || existsEc) continue;
        const auto content = muzaiten::native::readFileText(activePath, 256 * 1024);
        if (content) {
            const auto parsed = muzaiten::native::parseJson(*content);
            if (parsed && parsed->is_object() && !manifest(id, *parsed).empty()) {
                (*m_records)[id] = *parsed;
                continue;
            }
        }
        m_unreadable.push_back(id);
    }
}

std::string ExtensionReleaseStore::manifestInRoot(const std::string &root, const std::string &id, const muzaiten::native::Json &record)
{
    const auto directory = muzaiten::native::getString(record, "directory");
    if (root.empty() || !isValidIdentifier(id) || !isValidVersionDir(directory))
        return {};
    const auto fsPath = std::filesystem::path(root)
        / id / directory / (id + ".extension.json");
    const std::string expected = fsPath.string();
    if (canonicalString(fsPath) != expected) return {};
    return expected;
}

std::string ExtensionReleaseStore::manifest(const std::string &id, const muzaiten::native::Json &record) const
{
    return manifestInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFiles(const std::string &id, const muzaiten::native::Json &record) const
{
    return verifyManagedFilesInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFilesInRoot(const std::string &root, const std::string &id, const muzaiten::native::Json &record)
{
    using muzaiten::native::Json;
    constexpr std::int64_t metaLimit = 256LL << 10;
    constexpr std::int64_t entryLimit = 32LL << 20;
    constexpr int fileLimit = 256;

    const std::string manifestPath = manifestInRoot(root, id, record);
    if (manifestPath.empty()) return false;
    const auto versionDirFs = std::filesystem::path(manifestPath).parent_path();
    if (canonicalString(versionDirFs) != versionDirFs.string()) return false;

    const std::string expectedMetaDigest = muzaiten::native::getString(record, "installed_digest");
    if (!isLowerHex64(expectedMetaDigest)) return false;

    ScopedFd versionDir(::open(versionDirFs.c_str(),
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!versionDir.valid()) return false;

    ScopedFd releaseDir(::openat(versionDir.fd, ".release", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!releaseDir.valid()) return false;

    ScopedFd metaFd(::openat(releaseDir.fd, "metadata.json", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!metaFd.valid()) return false;

    std::string metaBytes;
    if (!readRegularFd(metaFd.fd, metaLimit, false, metaBytes)) return false;
    const std::string actualMetaHex = muzaiten::native::sha256Hex(metaBytes);
    if (actualMetaHex != expectedMetaDigest)
        return false;

    const auto parsedMeta = muzaiten::native::parseJsonObject(metaBytes);
    if (!parsedMeta) return false;
    const Json &meta = *parsedMeta;
    const std::string expectedVersion = muzaiten::native::getString(record, "version");
    if (muzaiten::native::getString(meta, "format") != "muzaiten-release/1"
        || muzaiten::native::getString(meta, "id") != id
        || (!expectedVersion.empty() && muzaiten::native::getString(meta, "version") != expectedVersion))
        return false;

    const Json *filesPtr = muzaiten::native::getObject(meta, "files");
    if (filesPtr == nullptr) return false;
    const Json &files = *filesPtr;
    if (files.empty() || static_cast<int>(files.size()) > fileLimit
        || !files.contains(id + ".extension.json"))
        return false;

    std::unordered_set<std::string> expectedFiles;
    std::unordered_set<std::string> expectedDirs{".release"};
    for (auto it = files.begin(); it != files.end(); ++it) {
        const std::string &relPath = it.key();
        if (!validSafeRelativePath(relPath) || !it.value().is_string()) return false;
        const std::string &expectedDigest = it.value().get_ref<const std::string &>();
        if (!isLowerHex64(expectedDigest)) return false;
        expectedFiles.insert(relPath);
        const auto parts = muzaiten::native::split(relPath, '/', true);
        int currentDirFd = versionDir.fd;
        ScopedFd ownedDir;
        std::string dirPrefix;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            dirPrefix = dirPrefix.empty() ? std::string(parts[i]) : (dirPrefix + '/' + std::string(parts[i]));
            expectedDirs.insert(dirPrefix);
            const std::string name(parts[i]);
            ScopedFd nextDir(::openat(currentDirFd, name.c_str(),
                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!nextDir.valid()) return false;
            ownedDir = std::move(nextDir);
            currentDirFd = ownedDir.fd;
        }
        const std::string leaf(parts.back());
        ScopedFd fileFd(::openat(currentDirFd, leaf.c_str(),
                                 O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        if (!fileFd.valid()) return false;

        std::string actualDigest;
        if (!hashRegularFd(fileFd.fd, entryLimit, actualDigest)) return false;
        if (actualDigest != expectedDigest) return false;
    }
    int entryCount = 0;
    return verifyDirectoryTreeContainsOnlyExpected(
        versionDir.fd, {}, expectedFiles, expectedDirs, 0, entryCount, fileLimit + 64);
}

std::vector<std::string> ExtensionReleaseStore::directories() const
{
    std::vector<std::string> result;
    if (!m_records->is_object()) return result;
    for (auto it = m_records->begin(); it != m_records->end(); ++it) {
        const auto path = manifest(it.key(), it.value());
        if (!path.empty()) {
            result.push_back(std::filesystem::path(path).parent_path().string());
        }
    }
    return result;
}

const muzaiten::native::Json &ExtensionReleaseStore::records() const
{
    return *m_records;
}

bool ExtensionReleaseStore::save(const std::string &id, const muzaiten::native::Json &record)
{
    using muzaiten::native::Json;
    if (manifest(id, record).empty()) return false;
    const Json prior = muzaiten::native::getObjectOrEmpty(*m_records, id);
    const auto extDir = std::filesystem::path(m_root) / id;
    const auto activeFs = extDir / "active.json";
    muzaiten::native::LockFile writer(extDir / "release.lock");
    writer.setStaleLockTimeMs(0);
    if (!writer.tryLock()) return false;
    std::error_code existsEc;
    if (std::filesystem::exists(activeFs, existsEc) && !existsEc) {
        if (!m_records->contains(id)) return false;
        const auto existing = muzaiten::native::readFileText(activeFs, 256 * 1024);
        if (!existing) return false;
        const auto parsed = muzaiten::native::parseJson(*existing);
        const Json parsedObj = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (parsedObj != prior) return false;
    } else if (m_records->contains(id)) return false;
    if (prior == record) return true;
    const std::string data = muzaiten::native::dumpJson(record);
    const bool durable = muzaiten::native::atomicWriteFile(activeFs, std::string_view(data), 0644).has_value();
    if (!durable) return false;
    (*m_records)[id] = record;
    const auto previous = muzaiten::native::getString(prior, "previous");
    if (!previous.empty() && previous != muzaiten::native::getString(record, "previous")
        && previous != muzaiten::native::getString(record, "directory")) {
        const auto obsolete = manifest(id, Json{{"directory", previous}});
        if (!obsolete.empty()) {
            std::error_code rmEc;
            std::filesystem::remove_all(std::filesystem::path(obsolete).parent_path(), rmEc);
        }
    }
    return true;
}

void ExtensionReleaseStore::cancelDownload()
{
    const auto cancels = std::exchange(m_workerCancels, {});
    for (const auto &flag : cancels) {
        if (flag) flag->store(true, std::memory_order_release);
    }
}

void ExtensionReleaseStore::prepare(muzaiten::native::AliveToken owner, std::string operation, const muzaiten::native::Json &choices,
                                    const std::vector<std::string> &local, std::function<void(muzaiten::native::Json)> done)
{
    using muzaiten::native::Json;
    const auto embedded = muzaiten::extensions::embeddedExtensionReleaseWorker();
    if (m_root.empty() || embedded.empty()) {
        done(Json{{"error", "Managed extension installer unavailable"}});
        return;
    }
    std::vector<std::string> allLocal = local;
    allLocal.insert(allLocal.end(), m_unreadable.begin(), m_unreadable.end());
    Json req{
        {"operation", operation},
        {"root", m_root},
        {"records", *m_records},
        {"host_version", std::string(muzaiten::buildVersion)},
        {"local", muzaiten::native::toJsonStringArray(allLocal)},
    };
    for (const char *key : {"archive", "signature", "id", "confirm_key", "confirm_unsigned"}) {
        if (const Json *val = muzaiten::native::findField(choices, key); val != nullptr) {
            req[key] = *val;
        }
    }
#ifdef MUZAITEN_RELEASE_FIXTURES
    req["policy"] = Json{
        {"key", envString("MUZAITEN_FIXTURE_CERTIFICATE")},
        {"fingerprint", envString("MUZAITEN_FIXTURE_FINGERPRINT")},
        {"test_origin", envString("MUZAITEN_FIXTURE_RELEASE_ORIGIN")},
        {"interrupt_version", envString("MUZAITEN_FIXTURE_INTERRUPT_VERSION")},
    };
#endif

    std::erase_if(m_workerCancels, [](const std::shared_ptr<std::atomic<bool>> &f) {
        return !f || f->load(std::memory_order_acquire);
    });
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    m_workerCancels.push_back(cancelFlag);

    const bool hasOwner = !owner.isEmpty();
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();

    // A full-size archive needs ten minutes at about 1 Mbit/s. The worker itself ends a stalled read after 12 seconds.
    const bool download = operation == "download";
    const std::chrono::milliseconds timeout = download ? std::chrono::minutes(10) : std::chrono::minutes(1);

    std::string stdinStr = muzaiten::native::dumpJson(req);
    std::string scriptStr(reinterpret_cast<const char *>(embedded.data()), embedded.size());

    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, owner = std::move(owner), hasOwner, cancelFlag, download, timeout, stdinStr = std::move(stdinStr),
         scriptStr = std::move(scriptStr), done = std::move(done)]() mutable {
            muzaiten::native::ProcessSpec spec;
            spec.executable = "/usr/bin/python3";
            spec.args = {"-ISB", "-c", std::move(scriptStr)};
            spec.inheritEnvironment = false;
            spec.env = {{"PATH", "/usr/bin:/bin"}, {"LC_ALL", "C.UTF-8"}};
            spec.newProcessGroup = true;
            spec.killOnParentDeath = true;

            const auto res = muzaiten::native::runSync(
                spec,
                timeout,
                stdinStr,
                16 * 1024 * 1024,
                [cancelFlag, hasOwner, owner]() {
                    return cancelFlag->load(std::memory_order_acquire) || (hasOwner && !owner.alive());
                });

            Json reply;
            if (!res.error.empty()) {
                reply = Json{{"error", "Cannot start the isolated release verifier"}};
            } else if (res.timedOut && download) {
                reply = Json{{"error", "The extension download did not finish within ten minutes"}};
            } else {
                const auto parsed = muzaiten::native::parseJson(res.stdoutData);
                if (!res.ok() || !parsed || !parsed->is_object() || parsed->empty()) {
                    reply = Json{{"error", "The isolated release verifier did not finish"}};
                } else {
                    reply = *parsed;
                }
            }

            if (hasOwner) {
                if (!owner.alive()) return;
                muzaiten::native::postGuarded(*ownerLoop, owner, [done = std::move(done), reply = std::move(reply)]() mutable {
                    if (done) done(std::move(reply));
                });
            } else {
                ownerLoop->post([done = std::move(done), reply = std::move(reply)]() mutable {
                    if (done) done(std::move(reply));
                });
            }
        });
}
