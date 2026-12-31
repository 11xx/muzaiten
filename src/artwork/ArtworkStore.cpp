#include "artwork/ArtworkStore.h"

#include "core/FileIdentity.h"

#include <sqlite3.h>
#include <taglib/fileref.h>
#include <taglib/tlist.h>
#include <taglib/tvariant.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <map>
#include <sstream>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::artwork {
namespace {

constexpr int kSweepBatch = 128;
// Room for the covers on screen. A smaller pool evicts each one as the next arrives.
constexpr std::int64_t kWorkingSetBytes = 32LL * 1024 * 1024;
constexpr std::int64_t kThirtyDaysSeconds = 30LL * 24 * 60 * 60;

struct StmtGuard {
    sqlite3_stmt *stmt = nullptr;
    StmtGuard() = default;
    ~StmtGuard() { if (stmt != nullptr) sqlite3_finalize(stmt); }
    StmtGuard(const StmtGuard &) = delete;
    StmtGuard &operator=(const StmtGuard &) = delete;
};

std::int64_t nowEpochSeconds() noexcept
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

std::int64_t nowEpochMillis() noexcept
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::int64_t statMtimeNs(const struct stat &st) noexcept
{
    return static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL
        + static_cast<std::int64_t>(st.st_mtim.tv_nsec);
}

bool isValidSha256Hex(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

std::string toLowerAscii(std::string_view s)
{
    std::string out(s);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool ensureDirMode0700(const std::string &path) noexcept
{
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) return false;
    ::chmod(path.c_str(), 0700);
    return true;
}

bool fileExistsNonEmpty(const std::string &path) noexcept
{
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

std::vector<std::uint8_t> readRegularFileBytes(const std::string &path, std::uint64_t maxBytes)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0
        || static_cast<std::uint64_t>(st.st_size) > maxBytes) {
        ::close(fd);
        return {};
    }
    const std::size_t expected = static_cast<std::size_t>(st.st_size);
    std::vector<std::uint8_t> out(expected);
    std::size_t offset = 0;
    while (offset < expected) {
        const ssize_t n = ::read(fd, out.data() + offset, expected - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return {};
        }
        if (n == 0) break;
        offset += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(offset);
    return out;
}

bool writeAllFd(int fd, std::span<const std::uint8_t> data) noexcept
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

VolumeSpace queryVolumeSpacePosix(const std::string &path) noexcept
{
    struct statvfs vfs{};
    if (::statvfs(path.c_str(), &vfs) != 0) return {};
    const std::uint64_t frsize = vfs.f_frsize > 0 ? vfs.f_frsize : vfs.f_bsize;
    const std::uint64_t avail = static_cast<std::uint64_t>(vfs.f_bavail) * frsize;
    const std::uint64_t total = static_cast<std::uint64_t>(vfs.f_blocks) * frsize;
    const auto capI64 = [](std::uint64_t v) -> std::int64_t {
        constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        return static_cast<std::int64_t>(std::min(v, kMax));
    };
    return {capI64(avail), capI64(total)};
}

std::string stripLastExtension(std::string_view fileName)
{
    const std::size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot == 0) return std::string(fileName);
    return std::string(fileName.substr(0, dot));
}

std::string fileExtensionLower(std::string_view fileName)
{
    const std::size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= fileName.size()) return {};
    return toLowerAscii(fileName.substr(dot + 1));
}

// True for "back", "scans", "booklet 02", "backcover" or "coverback". Longer words such as
// "mobile" do not count, and neither do the words of the album's own name.
bool namesOtherSleevePart(std::string name, std::string_view albumHint)
{
    if (!albumHint.empty()) {
        const std::size_t at = (" " + name + " ").find(" " + std::string(albumHint) + " ");
        if (at != std::string::npos) name.replace(at, albumHint.size(), " ");
    }
    std::istringstream words(name);
    for (std::string word; words >> word;) {
        if (word.starts_with("cover")) word.erase(0, std::string_view("cover").size());
        for (const std::string_view part : {"back", "booklet", "obi", "insert", "scan"}) {
            if (!word.starts_with(part)) continue;
            const std::string_view rest = std::string_view(word).substr(part.size());
            if (rest == "s" || rest == "cover" || rest.find_first_not_of("0123456789") == rest.npos) return true;
        }
    }
    return false;
}

// Normalizes an art filename stem: strips bracketed tags, lowercases ASCII,
// replaces non-alphanumeric separators with single spaces.
std::string normalizedArtName(std::string_view fileName, bool stripExt = true)
{
    std::string stem = stripExt ? stripLastExtension(fileName) : std::string(fileName);
    // Remove bracketed/parenthesized segments like [front] or (scan).
    std::string noBrackets;
    noBrackets.reserve(stem.size());
    int parenDepth = 0;
    int bracketDepth = 0;
    for (char c : stem) {
        if (c == '(') { ++parenDepth; continue; }
        if (c == ')' && parenDepth > 0) { --parenDepth; continue; }
        if (c == '[') { ++bracketDepth; continue; }
        if (c == ']' && bracketDepth > 0) { --bracketDepth; continue; }
        if (parenDepth == 0 && bracketDepth == 0) noBrackets.push_back(c);
    }

    std::string out;
    out.reserve(noBrackets.size());
    bool lastWasSpace = true;
    for (unsigned char uc : noBrackets) {
        if (uc >= 'A' && uc <= 'Z') {
            out.push_back(static_cast<char>(uc - 'A' + 'a'));
            lastWasSpace = false;
        } else if ((uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9') || uc >= 0x80) {
            out.push_back(static_cast<char>(uc));
            lastWasSpace = false;
        } else {
            if (!lastWasSpace) {
                out.push_back(' ');
                lastWasSpace = true;
            }
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// macOS stores a file's extra attributes beside it on network and exFAT
// drives. "._cover.jpg" has the name of an image and none of its content.
bool isAppleDoubleName(std::string_view fileName) noexcept
{
    return fileName.starts_with("._");
}

int artCandidateScore(std::string_view fileName, std::string_view albumHint)
{
    const std::string name = normalizedArtName(fileName, true);
    if (name.empty()) return 0;

    int score = 30;
    if (name == "cover" || name == "folder" || name == "front") {
        score = 100;
    } else if (name.starts_with("cover") || name.starts_with("front")) {
        score = 90;
    } else if (name.find("cover") != std::string::npos
               || name.find("front") != std::string::npos
               || name.find("folder") != std::string::npos
               || name.find("album") != std::string::npos
               || name.find("artwork") != std::string::npos) {
        score = 75;
    }
    if (!albumHint.empty()
        && (name == albumHint || name.find(albumHint) != std::string::npos
            || albumHint.find(name) != std::string::npos)) {
        score += 20;
    }
    if (namesOtherSleevePart(name, albumHint)) {
        score -= 25;
    }
    return std::max(1, score);
}

bool isLikelyArtSubdirName(std::string_view dirName)
{
    const std::string name = normalizedArtName(dirName, false);
    return name == "cover" || name == "covers"
        || name == "art" || name == "artwork"
        || name == "scan" || name == "scans"
        || name == "image" || name == "images"
        || name == "booklet" || name == "booklets"
        || name.starts_with("cover ") || name.starts_with("covers ");
}

std::string joinPath(const std::string &dir, std::string_view child)
{
    if (dir.empty()) return std::string(child);
    if (dir.back() == '/') return dir + std::string(child);
    return dir + "/" + std::string(child);
}

// Readable images in one directory, best first.
std::vector<std::string> rankedImagesInDir(const std::string &dirPath, std::string_view albumHint)
{
    DIR *d = ::opendir(dirPath.c_str());
    if (!d) return {};

    std::vector<std::string> names;
    while (struct dirent *ent = ::readdir(d)) {
        const std::string_view n(ent->d_name);
        if (n == "." || n == ".." || isAppleDoubleName(n)) continue;
        if (!isSupportedImageExtension(fileExtensionLower(n))) continue;
        names.emplace_back(n);
    }
    ::closedir(d);

    std::sort(names.begin(), names.end());

    std::vector<std::pair<int, std::string>> scored;
    for (const std::string &name : names) {
        const std::string full = joinPath(dirPath, name);
        struct stat st{};
        if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(full.c_str(), R_OK) != 0) {
            continue;
        }
        const int score = artCandidateScore(name, albumHint);
        if (score > 0) scored.emplace_back(score, full);
    }
    std::ranges::stable_sort(scored, std::ranges::greater{}, &std::pair<int, std::string>::first);
    std::vector<std::string> paths;
    paths.reserve(scored.size());
    for (auto &[score, path] : scored) paths.push_back(std::move(path));
    return paths;
}

std::string bestImageInDir(const std::string &dirPath, std::string_view albumHint)
{
    auto ranked = rankedImagesInDir(dirPath, albumHint);
    return ranked.empty() ? std::string{} : std::move(ranked.front());
}

std::string sourceIdentitySuffix(const struct stat &st)
{
    return ":" + std::to_string(st.st_ino) + ":"
        + std::to_string(st.st_ctim.tv_sec) + ":" + std::to_string(st.st_ctim.tv_nsec);
}

std::string sourceIdentity(const std::string &path, const struct stat &st)
{
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto fsid = muzaiten::fs_identity::isAnonymousDevice(dev)
        ? muzaiten::fs_identity::filesystemIdForPath(path.c_str())
        : 0;
    return muzaiten::fs_identity::stableVolumeToken(dev, fsid) + sourceIdentitySuffix(st);
}

// Fixing a file's permissions does not touch its folder, so a folder with such
// an image must be looked at again.
bool hasUnreadableImage(const std::string &dirPath)
{
    DIR *d = ::opendir(dirPath.c_str());
    if (!d) return false;
    bool found = false;
    while (!found) {
        const struct dirent *ent = ::readdir(d);
        if (ent == nullptr) break;
        if (!isSupportedImageExtension(fileExtensionLower(ent->d_name))) continue;
        const std::string full = joinPath(dirPath, ent->d_name);
        struct stat st{};
        found = ::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(full.c_str(), R_OK) != 0;
    }
    ::closedir(d);
    return found;
}

std::string directoryIdentity(const std::string &path, const struct stat &st)
{
    return std::to_string(statMtimeNs(st)) + ":" + sourceIdentity(path, st);
}

bool sourceIdentityMatchesPersisted(std::string_view stored, std::string_view liveIdentity,
    const struct stat &liveSt)
{
    if (stored == liveIdentity) return true;
    const auto liveDev = static_cast<std::uint64_t>(liveSt.st_dev);
    if (!muzaiten::fs_identity::isAnonymousDevice(liveDev)) return false;
    const std::string suffix = sourceIdentitySuffix(liveSt);
    if (stored.size() <= suffix.size() || !stored.ends_with(suffix)) return false;
    const std::string_view storedPrefix = stored.substr(0, stored.size() - suffix.size());
    const auto storedDev = muzaiten::fs_identity::parseDecimalU64(storedPrefix);
    return storedDev.has_value() && muzaiten::fs_identity::isAnonymousDevice(*storedDev);
}

bool directoryIdentityMatchesPersisted(std::string_view stored, std::string_view liveIdentity,
    const struct stat &liveSt)
{
    if (stored == liveIdentity) return true;
    const std::string mtimePrefix = std::to_string(statMtimeNs(liveSt)) + ":";
    if (!stored.starts_with(mtimePrefix) || !liveIdentity.starts_with(mtimePrefix)) return false;
    return sourceIdentityMatchesPersisted(
        stored.substr(mtimePrefix.size()), liveIdentity.substr(mtimePrefix.size()), liveSt);
}

// Include every candidate art directory, even when it has no images.
std::pair<std::string, std::string> probeFolderArtOnDisk(
    const std::string &dirPath, const std::function<void(const std::string &)> &watch)
{
    static constexpr std::array<std::string_view, 20> kPriorityCandidates = {
        "cover.jpg",   "Cover.jpg",   "cover.jpeg",  "Cover.jpeg",
        "cover.png",   "Cover.png",   "folder.jpg",  "Folder.jpg",
        "folder.png",  "Folder.png",  "front.jpg",   "Front.jpg",
        "front.jpeg",  "Front.jpeg",  "front.png",   "Front.png",
        "album.jpg",   "Album.jpg",   "artwork.jpg", "Artwork.jpg",
    };

    // Always inspect art subdirs to build subdirsDigest for reliable invalidation.
    std::vector<std::pair<std::string, std::string>> artSubdirs;
    DIR *d = ::opendir(dirPath.c_str());
    if (d) {
        std::vector<std::string> subNames;
        while (struct dirent *ent = ::readdir(d)) {
            const std::string_view n(ent->d_name);
            if (n == "." || n == "..") continue;
            if (isLikelyArtSubdirName(n)) {
                subNames.emplace_back(n);
            }
        }
        ::closedir(d);
        std::sort(subNames.begin(), subNames.end());
        for (const std::string &name : subNames) {
            const std::string subPath = joinPath(dirPath, name);
            struct stat st{};
            if (::lstat(subPath.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && ::access(subPath.c_str(), R_OK | X_OK) == 0) {
                watch(subPath);
                artSubdirs.emplace_back(name, directoryIdentity(subPath, st));
            }
        }
    }

    std::string subdirsDigest;
    for (const auto &[name, identity] : artSubdirs) {
        subdirsDigest += name;
        subdirsDigest.push_back('=');
        subdirsDigest += identity;
        subdirsDigest.push_back(';');
    }

    // 1. Priority filenames directly inside dirPath.
    for (std::string_view cand : kPriorityCandidates) {
        const std::string full = joinPath(dirPath, cand);
        struct stat st{};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(full.c_str(), R_OK) == 0) {
            return {full, std::move(subdirsDigest)};
        }
    }

    // 2. Best scored image directly in dirPath.
    const std::string dirBase = std::filesystem::path(dirPath).filename().string();
    const std::string albumHint = normalizedArtName(dirBase, false);
    if (std::string direct = bestImageInDir(dirPath, albumHint); !direct.empty()) {
        return {std::move(direct), std::move(subdirsDigest)};
    }

    // 3. Best scored image inside likely art subdirectories.
    for (const auto &[name, identity] : artSubdirs) {
        (void)identity;
        const std::string subPath = joinPath(dirPath, name);
        if (std::string nested = bestImageInDir(subPath, albumHint); !nested.empty()) {
            return {std::move(nested), std::move(subdirsDigest)};
        }
    }

    return {{}, std::move(subdirsDigest)};
}

// Check known art subdirectories without enumerating the album again.
bool verifySubdirsDigestLive(const std::string &dirPath, std::string_view subdirsDigest,
                             const std::function<void(const std::string &)> &watch)
{
    if (subdirsDigest.empty()) return true;
    std::size_t pos = 0;
    while (pos < subdirsDigest.size()) {
        const std::size_t semi = subdirsDigest.find(';', pos);
        const std::size_t end = (semi == std::string::npos) ? subdirsDigest.size() : semi;
        const std::string_view token(subdirsDigest.data() + pos, end - pos);
        pos = (semi == std::string::npos) ? subdirsDigest.size() : semi + 1;
        if (token.empty()) continue;

        const std::size_t eq = token.rfind('=');
        if (eq == std::string_view::npos) return false;
        const std::string_view name = token.substr(0, eq);
        const std::string_view identity = token.substr(eq + 1);
        const std::string subPath = joinPath(dirPath, name);
        struct stat st{};
        watch(subPath);
        if (::lstat(subPath.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
        if (!directoryIdentityMatchesPersisted(identity, directoryIdentity(subPath, st), st)) return false;
    }
    return true;
}

// Taggers add file icons, back covers and artist photos in any order. Prefer
// the front cover, then the first picture that is not an icon.
// The pictures after the first answer only when the ones before are damaged.
struct EmbeddedPicture {
    std::uint32_t index = 0;
    TagLib::ByteVector data;

    std::vector<std::uint8_t> bytes() const
    {
        const auto *begin = reinterpret_cast<const std::uint8_t *>(data.data());
        return {begin, begin + data.size()};
    }
};

std::vector<EmbeddedPicture> embeddedPictures(const std::string &filePath)
{
    constexpr std::size_t kMaxPictures = 4;
    if (filePath.empty()) return {};
    TagLib::FileRef file(filePath.c_str(), false);
    if (file.isNull()) return {};
    std::vector<std::pair<int, EmbeddedPicture>> ranked;
    std::uint32_t index = 0;
    for (const auto &picture : file.complexProperties("PICTURE")) {
        const TagLib::String type = picture.value("pictureType").value<TagLib::String>();
        const int rank = type == "Front Cover" ? 0 : type != "File Icon" && type != "Other File Icon" ? 1 : 2;
        auto data = picture.value("data").value<TagLib::ByteVector>();
        if (!data.isEmpty() && static_cast<std::uint64_t>(data.size()) <= kMaxEncodedFileBytes)
            ranked.push_back({rank, {index, std::move(data)}});
        ++index;
    }
    std::ranges::stable_sort(ranked, {}, &std::pair<int, EmbeddedPicture>::first);
    if (ranked.size() > kMaxPictures) ranked.resize(kMaxPictures);
    std::vector<EmbeddedPicture> out;
    for (auto &[rank, picture] : ranked) out.push_back(std::move(picture));
    return out;
}

std::vector<int> targetTiersFor(int requestedTier)
{
    std::vector<int> tiers;
    for (int t : ArtworkSizing::kCanonicalTiers) {
        if (t <= requestedTier) tiers.push_back(t);
    }
    if (std::find(tiers.begin(), tiers.end(), requestedTier) == tiers.end()) {
        tiers.push_back(requestedTier);
    }
    return tiers;
}

std::string renditionRelPath(const std::string &contentId, int tier, RenditionFormat fmt)
{
    const std::string ext = (fmt == RenditionFormat::Png) ? ".png" : ".jpg";
    return contentId.substr(0, 2) + "/" + contentId + "-" + std::to_string(tier) + ext;
}

std::string localDirectory(std::string_view directory, std::string_view filePath)
{
    return directory.empty() ? std::filesystem::path(filePath).parent_path().string()
                             : std::string(directory);
}

} // namespace

// Only workers install watches or inspect media. Warm probes consume a bounded
// batch of already queued notifications and require an unexpired observation.
// A folder's first choice covers an album. Embedded art, misses and an image
// that replaces a damaged first choice belong to one request.
struct ArtworkStore::LocalValidation {
    using Clock = std::chrono::steady_clock;
    struct Observation {
        Clock::time_point expires = Clock::now() + std::chrono::seconds(15);
        std::vector<std::pair<int, std::uint64_t>> watches;
        std::string directory;
        std::string contentId;
        std::string sourcePath;
        LocalArtSourceKind kind = LocalArtSourceKind::None;
        // The folder's own cover answers for every song in it.
        bool shared = false;
    };

    const int fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    std::mutex mutex;
    std::mutex registrationMutex;
    std::map<int, std::uint64_t> versions;
    std::unordered_set<int> changed;
    std::function<void()> wake;
    std::uint64_t sequence = 0;
    std::unordered_map<std::string, Observation> observations;
    std::deque<std::string> order;
    std::array<std::mutex, 64> albumLocks;

    ~LocalValidation() { if (fd >= 0) ::close(fd); }

    void watch(Observation &obs, const std::string &path)
    {
        constexpr auto mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO
            | IN_ATTRIB | IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF;
        if (fd < 0 || obs.watches.size() >= 32 || obs.expires == Clock::time_point{}) {
            obs.expires = {};
            return;
        }
        // Keep watch replacement atomic with respect to other workers. Probes
        // never wait for inotify_add_watch to resolve a media path.
        std::scoped_lock registration(registrationMutex);
        const int wd = ::inotify_add_watch(fd, path.c_str(), mask);
        if (wd < 0) {
            obs.expires = {};
            return;
        }
        std::scoped_lock lock(mutex);
        if (!versions.contains(wd) && versions.size() >= 4096) {
            const auto oldest = versions.begin();
            ::inotify_rm_watch(fd, oldest->first);
            versions.erase(oldest);
        }
        const auto it = versions.try_emplace(wd, ++sequence).first;
        obs.watches.emplace_back(wd, it->second);
    }

    void markChanged(int wd)
    {
        if (!wake || changed.contains(-1)) return;
        const bool first = changed.empty();
        if (changed.size() >= 4096) wd = -1;
        changed.insert(wd);
        if (first) wake();
    }

    bool drainLocked()
    {
        if (fd < 0) return false;
        alignas(inotify_event) char buffer[8192];
        for (int batch = 0; batch < 2; ++batch) {
            const ssize_t bytes = ::read(fd, buffer, sizeof(buffer));
            if (bytes < 0) return errno == EAGAIN;
            for (ssize_t pos = 0; pos < bytes; ) {
                const auto *event = reinterpret_cast<const inotify_event *>(buffer + pos);
                pos += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
                if (event->mask & IN_Q_OVERFLOW) {
                    markChanged(-1);
                    for (auto &[wd, version] : versions) version = ++sequence;
                } else if (event->mask & IN_IGNORED) {
                    versions.erase(event->wd);
                } else if (auto it = versions.find(event->wd); it != versions.end()) {
                    markChanged(event->wd);
                    it->second = ++sequence;
                }
            }
        }
        return false; // A backlog cannot establish freshness.
    }

    bool validLocked(const Observation &obs) const
    {
        if (obs.watches.empty() || Clock::now() >= obs.expires) return false;
        for (const auto &[wd, version] : obs.watches) {
            const auto it = versions.find(wd);
            if (it == versions.end() || it->second != version) return false;
        }
        return true;
    }

    std::optional<Observation> current(const std::string &dir, std::string_view file)
    {
        std::scoped_lock lock(mutex);
        if (!drainLocked()) return {};
        const auto shared = observations.find(localJobKey(dir, "", 0));
        if (shared != observations.end() && shared->second.shared
            && validLocked(shared->second)) return shared->second;
        const auto exact = observations.find(localJobKey(dir, file, 0));
        if (exact != observations.end() && validLocked(exact->second)) return exact->second;
        return {};
    }

    bool rememberLocked(const std::string &dir, const std::string &file, Observation obs)
    {
        // An unavailable watch disables reuse. A witnessed change during
        // selection invalidates the result itself, including a negative result.
        if (obs.expires == Clock::time_point{} || obs.watches.empty()) return true;
        if (!drainLocked() || !validLocked(obs)) return false;
        const auto key = localJobKey(dir, obs.shared ? "" : file, 0);
        if (!observations.contains(key)) {
            if (order.size() >= 4096) {
                observations.erase(order.front());
                order.pop_front();
            }
            order.push_back(key);
        }
        observations.insert_or_assign(key, std::move(obs));
        return true;
    }
};

ArtworkStore::ArtworkStore(StoreConfig config)
    : localValidation_(std::make_unique<LocalValidation>())
    , config_(std::move(config))
    , cacheDir_(config_.cacheDir)
    , storeDir_(joinPath(cacheDir_, "artwork-v2"))
    , dbPath_(joinPath(cacheDir_, "artwork-v2.sqlite"))
    , fixedBudgetBytes_(config_.fixedBudgetBytes > 0
                            ? std::max(config_.fixedBudgetBytes, config_.minFixedBudgetBytes)
                            : 0)
    , localAlbumCount_(std::max<std::int64_t>(0, config_.localAlbumCount))
    , gridTier_(ArtworkSizing::canonicalTier(config_.gridTier, false))
{
    localValidation_->wake = std::move(config_.onLocalChange);
    initializeDb();

    int numThreads = config_.workerThreads;
    if (numThreads <= 0) {
        const unsigned int hw = std::thread::hardware_concurrency();
        numThreads = std::clamp(static_cast<int>(hw / 2U), 2, 4);
    }
    workers_.reserve(static_cast<std::size_t>(numThreads));
    for (int i = 0; i < numThreads; ++i) {
        workers_.emplace_back([this] { workerLoop(); });
    }

    if (config_.runLegacyCleanup) {
        scheduleMaintenanceJob(JobKind::LegacyCleanup);
    }
    if (config_.runStartupSweep) {
        scheduleMaintenanceJob(JobKind::StartupSweep);
    }
}

ArtworkStore::~ArtworkStore()
{
    shutdown();
}

void ArtworkStore::initializeDb()
{
    std::scoped_lock lock(dbMutex_);
    if (cacheDir_.empty()) return;
    if (!ensureDirMode0700(cacheDir_) || !ensureDirMode0700(storeDir_)) return;
    openDbLocked();
}

bool ArtworkStore::openDbLocked()
{
    if (db_ != nullptr) return persistent_;
    int rc = openIndexLocked();
    if (rc == SQLITE_NOTADB || rc == SQLITE_CORRUPT) {
        // Everything in the index can be derived again from the music files and
        // services. The startup sweep collects the files it no longer names.
        for (const char *suffix : {"", "-wal", "-shm", "-journal"}) {
            ::unlink((dbPath_ + suffix).c_str());
        }
        rc = openIndexLocked();
    }
    return rc == SQLITE_OK;
}

int ArtworkStore::openIndexLocked()
{
    // Pre-create DB file with 0600 permissions so SQLite sidecars inherit them.
    const int created = ::open(dbPath_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (created >= 0) ::close(created);

    const int rc = sqlite3_open_v2(
        dbPath_.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK || db_ == nullptr) {
        if (db_ != nullptr) {
            sqlite3_close(db_);
            db_ = nullptr;
        }
        persistent_ = false;
        return rc != SQLITE_OK ? rc : SQLITE_NOMEM;
    }

    int lastResult = SQLITE_OK;
    auto execSql = [&](const char *sql) -> bool {
        char *err = nullptr;
        lastResult = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
        if (err != nullptr) sqlite3_free(err);
        return lastResult == SQLITE_OK;
    };

    int currentVersion = 0;
    {
        StmtGuard st;
        if (sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &st.stmt, nullptr) == SQLITE_OK
            && sqlite3_step(st.stmt) == SQLITE_ROW) {
            currentVersion = sqlite3_column_int(st.stmt, 0);
        }
    }

    auto ensureSourceIdentity = [&] {
        auto present = [&] {
            return sqlite3_table_column_metadata(db_, nullptr, "source_alias", "identity",
                                                 nullptr, nullptr, nullptr, nullptr, nullptr) == SQLITE_OK;
        };
        return present() || execSql("ALTER TABLE source_alias ADD COLUMN identity TEXT NOT NULL DEFAULT '';")
            || present();
    };

    const bool ok =
        execSql("PRAGMA busy_timeout=50;")
        && execSql("PRAGMA journal_mode=WAL;")
        && execSql("PRAGMA synchronous=NORMAL;")
        && execSql("PRAGMA journal_size_limit=8388608;")
        && execSql(
            "CREATE TABLE IF NOT EXISTS source_alias ("
            "  source_key TEXT PRIMARY KEY,"
            "  mtime_ns INTEGER NOT NULL,"
            "  file_size INTEGER NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL"
            ");")
        && ensureSourceIdentity()
        && execSql(
            "CREATE TABLE IF NOT EXISTS folder_probe ("
            "  dir_path TEXT PRIMARY KEY,"
            "  dir_mtime_ns INTEGER NOT NULL,"
            "  subdirs_digest TEXT NOT NULL,"
            "  resolved_path TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS ext_ref_alias ("
            "  extension_id TEXT NOT NULL,"
            "  connection_id TEXT NOT NULL,"
            "  artwork_ref TEXT NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  updated_at INTEGER NOT NULL,"
            "  PRIMARY KEY (extension_id, connection_id, artwork_ref)"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS ext_subject_alias ("
            "  extension_id TEXT NOT NULL,"
            "  connection_id TEXT NOT NULL,"
            "  subject_uri TEXT NOT NULL,"
            "  content_id TEXT NOT NULL,"
            "  source_ref TEXT NOT NULL DEFAULT '',"
            "  provisional INTEGER NOT NULL DEFAULT 0,"
            "  updated_at INTEGER NOT NULL,"
            "  PRIMARY KEY (extension_id, connection_id, subject_uri)"
            ");")
        && execSql(
            "CREATE TABLE IF NOT EXISTS renditions ("
            "  content_id TEXT NOT NULL,"
            "  tier INTEGER NOT NULL,"
            "  format INTEGER NOT NULL,"
            "  rel_path TEXT NOT NULL,"
            "  bytes INTEGER NOT NULL,"
            "  opaque INTEGER NOT NULL,"
            "  avg_rgb INTEGER NOT NULL,"
            "  last_access INTEGER NOT NULL,"
            "  last_delivered_ext INTEGER NOT NULL DEFAULT 0,"
            "  PRIMARY KEY (content_id, tier)"
            ");")
        && execSql("CREATE INDEX IF NOT EXISTS idx_renditions_last_access "
                   "ON renditions(last_access, content_id, tier);")
        // Legacy public rows have no ownership witness. Retain the bytes and
        // scoped lookups, but require a fresh publication for public reuse.
        && (currentVersion >= 3 || execSql(
            "BEGIN IMMEDIATE;"
            "ALTER TABLE ext_ref_alias ADD COLUMN provisional INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE ext_ref_alias ADD COLUMN source_version INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE ext_ref_alias ADD COLUMN representation_px INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE ext_ref_alias ADD COLUMN public_content TEXT NOT NULL DEFAULT '';"
            "ALTER TABLE ext_subject_alias ADD COLUMN source_version INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE ext_subject_alias ADD COLUMN representation_px INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE ext_subject_alias ADD COLUMN public_content TEXT NOT NULL DEFAULT '';"
            "PRAGMA user_version=3;"
            "COMMIT;"));

    persistent_ = ok;
    // The totals read every rendition row, so damage beyond the schema shows here.
    if (ok) lastResult = reloadPoolTotalsLocked();
    if (!ok || lastResult == SQLITE_NOTADB || lastResult == SQLITE_CORRUPT) {
        sqlite3_close(db_);
        db_ = nullptr;
        persistent_ = false;
        return lastResult != SQLITE_OK ? lastResult : SQLITE_ERROR;
    }
    return SQLITE_OK;
}

int ArtworkStore::reloadPoolTotalsLocked()
{
    poolBytes_ = 0;
    entryCount_ = 0;
    if (!persistent_ || db_ == nullptr) return SQLITE_MISUSE;

    StmtGuard st;
    int rc = sqlite3_prepare_v2(
        db_,
        "SELECT COUNT(*), COALESCE(SUM(bytes), 0), COALESCE(MAX(last_access), 0) FROM renditions",
        -1, &st.stmt, nullptr);
    if (rc != SQLITE_OK) return rc;
    rc = sqlite3_step(st.stmt);
    if (rc != SQLITE_ROW) return rc;
    entryCount_ = sqlite3_column_int64(st.stmt, 0);
    poolBytes_ = sqlite3_column_int64(st.stmt, 1);
    lastAccessCounter_ = std::max<std::int64_t>(lastAccessCounter_, sqlite3_column_int64(st.stmt, 2));
    return SQLITE_OK;
}

std::int64_t ArtworkStore::recentExtensionBytesLocked(std::int64_t nowSec) const
{
    if (!persistent_ || db_ == nullptr) return 0;
    const std::int64_t cutoff = nowSec - kThirtyDaysSeconds;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT COALESCE(SUM(bytes), 0) FROM renditions WHERE last_delivered_ext >= ?1 AND last_delivered_ext > 0",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_int64(st.stmt, 1, cutoff);
    if (sqlite3_step(st.stmt) == SQLITE_ROW) {
        return sqlite3_column_int64(st.stmt, 0);
    }
    return 0;
}

std::int64_t ArtworkStore::nextAccessLocked()
{
    const std::int64_t nowMs = nowEpochMillis();
    lastAccessCounter_ = std::max(lastAccessCounter_ + 1, nowMs);
    return lastAccessCounter_;
}

ArtworkSizing::PoolBudgetResult ArtworkStore::computeBudgetLocked(std::int64_t nowSec) const
{
    VolumeSpace space;
    if (config_.volumeSpaceProvider) {
        space = config_.volumeSpaceProvider(storeDir_);
    } else {
        space = queryVolumeSpacePosix(storeDir_);
    }

    ArtworkSizing::PoolBudgetInputs in;
    in.localAlbumCount = localAlbumCount_;
    in.gridTier = gridTier_;
    in.recentExtensionBytes30d = recentExtensionBytesLocked(nowSec);
    in.poolBytes = poolBytes_;
    in.volumeFreeBytes = space.freeBytes;
    in.volumeTotalBytes = space.totalBytes;
    in.fixedBudgetBytes = fixedBudgetBytes_;
    in.autoFloorBytes = config_.autoFloorBytes;
    in.minFixedBudgetBytes = config_.minFixedBudgetBytes;
    in.minFreeReserveBytes = config_.minFreeReserveBytes;
    auto budget = ArtworkSizing::computePoolBudget(in);
    if (budget.limitedByFreeSpace && budget.effectiveBudgetBytes < kWorkingSetBytes) {
        // The reserve grows with the volume, so a large disk can fall below it
        // with plenty of room left. Scale down only with the space that remains.
        const std::int64_t available = std::max<std::int64_t>(0, space.freeBytes) + poolBytes_;
        const std::int64_t floor = std::min<std::int64_t>(kWorkingSetBytes, available / ArtworkSizing::kFreeSpaceDivisor);
        budget.effectiveBudgetBytes = std::max<std::int64_t>(budget.effectiveBudgetBytes, floor);
        if (!budget.isFixed) budget.autoCeilingBytes = budget.effectiveBudgetBytes;
    }
    return budget;
}

StoreStatus ArtworkStore::buildStatusLocked() const
{
    const auto budget = computeBudgetLocked(nowEpochSeconds());
    std::int64_t dbBytes = 0;
    struct stat st{};
    if (::stat(dbPath_.c_str(), &st) == 0) dbBytes += st.st_size;
    const std::string walPath = dbPath_ + "-wal";
    if (::stat(walPath.c_str(), &st) == 0) dbBytes += st.st_size;

    StoreStatus out;
    out.persistent = persistent_;
    out.isFixedBudget = budget.isFixed;
    out.effectiveBudgetBytes = budget.effectiveBudgetBytes;
    out.usedBytes = poolBytes_;
    out.diskBytes = poolBytes_ + dbBytes;
    out.entryCount = entryCount_;
    out.autoCeilingBytes = budget.autoCeilingBytes;
    out.fixedBudgetBytes = budget.fixedBudgetBytes;
    out.localAlbumCount = localAlbumCount_;
    out.gridTier = gridTier_;
    out.limitedByFreeSpace = budget.limitedByFreeSpace;
    return out;
}

void ArtworkStore::evictIfOverBudgetLocked(const std::string &protectedContentId)
{
    if (!persistent_ || db_ == nullptr) return;
    const auto budget = computeBudgetLocked(nowEpochSeconds());
    if (poolBytes_ <= budget.effectiveBudgetBytes) return;

    const std::int64_t targetBytes = (budget.effectiveBudgetBytes * 90LL) / 100LL;
    std::int64_t remainingBytes = poolBytes_;
    std::vector<std::tuple<std::string, int, std::string, std::int64_t>> victims;

    {
        StmtGuard st;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT content_id, tier, rel_path, bytes FROM renditions "
                "ORDER BY last_access ASC, content_id ASC, tier ASC",
                -1, &st.stmt, nullptr) != SQLITE_OK) {
            return;
        }
        while (remainingBytes > targetBytes && sqlite3_step(st.stmt) == SQLITE_ROW) {
            const char *cidPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 0));
            const int tier = sqlite3_column_int(st.stmt, 1);
            const char *relPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
            const std::int64_t bytes = sqlite3_column_int64(st.stmt, 3);
            std::string cid = cidPtr ? cidPtr : "";
            std::string rel = relPtr ? relPtr : "";
            if (!protectedContentId.empty() && cid == protectedContentId) continue;
            victims.emplace_back(std::move(cid), tier, std::move(rel), bytes);
            remainingBytes -= bytes;
        }
    }

    if (victims.empty()) return;

    // Delete index rows in a transaction first, then update in-memory totals
    // and unlink files only after COMMIT succeeds. Startup sweep cleans any
    // orphan files if the process terminates between COMMIT and unlink.
    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return;
    }

    std::int64_t evictedBytes = 0;
    std::int64_t evictedCount = 0;
    std::vector<std::string> evictedRelPaths;
    evictedRelPaths.reserve(victims.size());

    bool ok = true;
    {
        StmtGuard del;
        if (sqlite3_prepare_v2(db_, "DELETE FROM renditions WHERE content_id = ?1 AND tier = ?2", -1, &del.stmt, nullptr)
            != SQLITE_OK) {
            ok = false;
        } else {
            for (const auto &[cid, tier, rel, bytes] : victims) {
                sqlite3_reset(del.stmt);
                sqlite3_bind_text(del.stmt, 1, cid.c_str(), static_cast<int>(cid.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(del.stmt, 2, tier);
                const int rc = sqlite3_step(del.stmt);
                if (rc == SQLITE_DONE) {
                    if (sqlite3_changes(db_) > 0) {
                        evictedBytes += bytes;
                        evictedCount += 1;
                        if (!rel.empty()) {
                            evictedRelPaths.push_back(rel);
                        }
                    }
                } else {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok && sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err) == SQLITE_OK) {
        if (err) sqlite3_free(err);
        poolBytes_ = std::max<std::int64_t>(0, poolBytes_ - evictedBytes);
        entryCount_ = std::max<std::int64_t>(0, entryCount_ - evictedCount);
        if (evictedCount > 0) {
            std::scoped_lock slock(statsMutex_);
            stats_.evictionCount += static_cast<std::uint64_t>(evictedCount);
        }
        for (const std::string &rel : evictedRelPaths) {
            ::unlink(joinPath(storeDir_, rel).c_str());
        }
        if (!pruneAliasesLocked(pruneCursors_)) pruneCursors_ = {};
    } else {
        if (err) sqlite3_free(err);
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}

std::optional<ArtworkStore::RenditionRow> ArtworkStore::findRenditionLocked(
    const std::string &contentId, int tier) const
{
    if (!persistent_ || db_ == nullptr || contentId.empty()) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT format, rel_path, bytes, opaque, avg_rgb FROM renditions "
            "WHERE content_id = ?1 AND tier = ?2",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int(st.stmt, 2, tier);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    RenditionRow row;
    row.contentId = contentId;
    row.tier = tier;
    row.format = (sqlite3_column_int(st.stmt, 0) == 1) ? RenditionFormat::Png : RenditionFormat::Jpeg;
    const char *rel = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
    row.relPath = rel ? rel : "";
    row.bytes = sqlite3_column_int64(st.stmt, 2);
    row.opaque = sqlite3_column_int(st.stmt, 3) != 0;
    row.avgRgb = static_cast<std::uint32_t>(sqlite3_column_int64(st.stmt, 4));
    return row;
}

int ArtworkStore::maxAvailableTierLocked(const std::string &contentId) const
{
    if (!persistent_ || db_ == nullptr || contentId.empty()) return 0;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT tier, rel_path FROM renditions WHERE content_id = ?1 ORDER BY tier DESC",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return 0;
    }
    sqlite3_bind_text(st.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
    while (sqlite3_step(st.stmt) == SQLITE_ROW) {
        const int tier = sqlite3_column_int(st.stmt, 0);
        const char *relPtr = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
        if (relPtr != nullptr && relPtr[0] != '\0'
            && fileExistsNonEmpty(joinPath(storeDir_, relPtr))) {
            return tier;
        }
    }
    return 0;
}

std::vector<int> ArtworkStore::missingCanonicalTiersLocked(const std::string &contentId, int requestedTier) const
{
    const auto targets = targetTiersFor(requestedTier);
    std::vector<int> missing;
    for (int t : targets) {
        auto row = findRenditionLocked(contentId, t);
        if (!row || !fileExistsNonEmpty(joinPath(storeDir_, row->relPath))) {
            missing.push_back(t);
        }
    }
    return missing;
}

void ArtworkStore::touchRenditionLocked(const std::string &contentId, int tier,
                                        bool isExtensionDelivery, std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    const std::int64_t access = nextAccessLocked();
    StmtGuard st;
    if (isExtensionDelivery) {
        if (sqlite3_prepare_v2(
                db_,
                "UPDATE renditions SET last_access = ?1, last_delivered_ext = ?2 "
                "WHERE content_id = ?3 AND tier = ?4",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st.stmt, 1, access);
            sqlite3_bind_int64(st.stmt, 2, nowSec);
            sqlite3_bind_text(st.stmt, 3, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 4, tier);
            sqlite3_step(st.stmt);
        }
    } else {
        if (sqlite3_prepare_v2(
                db_,
                "UPDATE renditions SET last_access = ?1 WHERE content_id = ?2 AND tier = ?3",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st.stmt, 1, access);
            sqlite3_bind_text(st.stmt, 2, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(st.stmt, 3, tier);
            sqlite3_step(st.stmt);
        }
    }
}

void ArtworkStore::upsertRenditionsLocked(const std::string &contentId,
                                          const std::vector<EncodedRendition> &emitted,
                                          const std::vector<std::string> &relPaths,
                                          bool isExtensionDelivery,
                                          std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr || emitted.empty()) return;

    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return;
    }

    std::int64_t bytesDelta = 0;
    std::int64_t countDelta = 0;
    bool ok = true;
    {
        StmtGuard ins;
        if (sqlite3_prepare_v2(
                db_,
                "INSERT INTO renditions "
                "(content_id, tier, format, rel_path, bytes, opaque, avg_rgb, last_access, last_delivered_ext) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9) "
                "ON CONFLICT(content_id, tier) DO UPDATE SET "
                "  format = excluded.format,"
                "  rel_path = excluded.rel_path,"
                "  bytes = excluded.bytes,"
                "  opaque = excluded.opaque,"
                "  avg_rgb = excluded.avg_rgb,"
                "  last_access = excluded.last_access,"
                "  last_delivered_ext = MAX(renditions.last_delivered_ext, excluded.last_delivered_ext)",
                -1, &ins.stmt, nullptr) != SQLITE_OK) {
            ok = false;
        } else {
            for (std::size_t i = 0; i < emitted.size(); ++i) {
                const auto &r = emitted[i];
                const std::string &rel = relPaths[i];
                const auto existing = findRenditionLocked(contentId, r.tier);
                const std::int64_t newBytes = static_cast<std::int64_t>(r.bytes.size());
                const std::int64_t access = nextAccessLocked();

                sqlite3_reset(ins.stmt);
                sqlite3_bind_text(ins.stmt, 1, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(ins.stmt, 2, r.tier);
                sqlite3_bind_int(ins.stmt, 3, r.format == RenditionFormat::Png ? 1 : 0);
                sqlite3_bind_text(ins.stmt, 4, rel.c_str(), static_cast<int>(rel.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int64(ins.stmt, 5, newBytes);
                sqlite3_bind_int(ins.stmt, 6, r.opaque ? 1 : 0);
                sqlite3_bind_int64(ins.stmt, 7, static_cast<std::int64_t>(r.avgRgb));
                sqlite3_bind_int64(ins.stmt, 8, access);
                sqlite3_bind_int64(ins.stmt, 9, isExtensionDelivery ? nowSec : 0);

                if (sqlite3_step(ins.stmt) == SQLITE_DONE) {
                    if (existing) {
                        bytesDelta += (newBytes - existing->bytes);
                    } else {
                        bytesDelta += newBytes;
                        countDelta += 1;
                    }
                } else {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok && sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err) == SQLITE_OK) {
        if (err) sqlite3_free(err);
        poolBytes_ = std::max<std::int64_t>(0, poolBytes_ + bytesDelta);
        entryCount_ = std::max<std::int64_t>(0, entryCount_ + countDelta);
    } else {
        if (err) sqlite3_free(err);
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}

std::optional<ArtworkStore::SourceAliasRow> ArtworkStore::lookupSourceAliasLocked(
    const std::string &sourceKey) const
{
    if (!persistent_ || db_ == nullptr) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT mtime_ns, file_size, content_id, identity FROM source_alias WHERE source_key = ?1",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, sourceKey.c_str(), static_cast<int>(sourceKey.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    SourceAliasRow row;
    row.mtimeNs = sqlite3_column_int64(st.stmt, 0);
    row.fileSize = sqlite3_column_int64(st.stmt, 1);
    const auto *identity = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 3));
    row.identity = identity ? identity : "";
    const char *cid = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
    row.contentId = cid ? cid : "";
    return row;
}

void ArtworkStore::upsertSourceAliasLocked(const std::string &sourceKey, std::int64_t mtimeNs,
                                           std::int64_t fileSize, const std::string &identity,
                                           const std::string &contentId, std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO source_alias (source_key, mtime_ns, file_size, content_id, updated_at, identity) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6) "
            "ON CONFLICT(source_key) DO UPDATE SET "
            "  mtime_ns = excluded.mtime_ns,"
            "  file_size = excluded.file_size,"
            "  identity = excluded.identity,"
            "  content_id = excluded.content_id,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, sourceKey.c_str(), static_cast<int>(sourceKey.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 2, mtimeNs);
        sqlite3_bind_int64(st.stmt, 3, fileSize);
        sqlite3_bind_text(st.stmt, 4, contentId.c_str(), static_cast<int>(contentId.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 5, nowSec);
        sqlite3_bind_text(st.stmt, 6, identity.c_str(), static_cast<int>(identity.size()), SQLITE_TRANSIENT);
        sqlite3_step(st.stmt);
    }
}

std::optional<ArtworkStore::FolderProbeRow> ArtworkStore::lookupFolderProbeLocked(
    const std::string &dirPath) const
{
    if (!persistent_ || db_ == nullptr) return std::nullopt;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT dir_mtime_ns, subdirs_digest, resolved_path FROM folder_probe WHERE dir_path = ?1",
            -1, &st.stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    sqlite3_bind_text(st.stmt, 1, dirPath.c_str(), static_cast<int>(dirPath.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;

    FolderProbeRow row;
    row.dirMtimeNs = sqlite3_column_int64(st.stmt, 0);
    const char *dig = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 1));
    const char *res = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
    row.subdirsDigest = dig ? dig : "";
    row.resolvedPath = res ? res : "";
    return row;
}

void ArtworkStore::upsertFolderProbeLocked(const std::string &dirPath, std::int64_t dirMtimeNs,
                                           const std::string &subdirsDigest, const std::string &resolvedPath,
                                           std::int64_t nowSec)
{
    if (!persistent_ || db_ == nullptr) return;
    StmtGuard st;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO folder_probe (dir_path, dir_mtime_ns, subdirs_digest, resolved_path, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, ?5) "
            "ON CONFLICT(dir_path) DO UPDATE SET "
            "  dir_mtime_ns = excluded.dir_mtime_ns,"
            "  subdirs_digest = excluded.subdirs_digest,"
            "  resolved_path = excluded.resolved_path,"
            "  updated_at = excluded.updated_at",
            -1, &st.stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(st.stmt, 1, dirPath.c_str(), static_cast<int>(dirPath.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 2, dirMtimeNs);
        sqlite3_bind_text(st.stmt, 3, subdirsDigest.c_str(), static_cast<int>(subdirsDigest.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(st.stmt, 4, resolvedPath.c_str(), static_cast<int>(resolvedPath.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(st.stmt, 5, nowSec);
        sqlite3_step(st.stmt);
    }
}

namespace {

void bindText(sqlite3_stmt *stmt, int index, const std::string &text)
{
    sqlite3_bind_text(stmt, index, text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
}

std::string columnText(sqlite3_stmt *stmt, int column)
{
    const auto *p = reinterpret_cast<const char *>(sqlite3_column_text(stmt, column));
    return p ? std::string(p, sqlite3_column_bytes(stmt, column)) : std::string{};
}

} // namespace

std::optional<ArtworkStore::AliasRow> ArtworkStore::lookupAliasLocked(
    AliasKind kind, const ExtensionRequest &request) const
{
    const bool subject = kind == AliasKind::Subject;
    const auto &key = subject ? request.subjectUri : request.artworkRef;
    if (!persistent_ || !db_ || request.extensionId.empty() || key.empty()) return std::nullopt;
    const char *sql = subject
        ? "SELECT content_id, source_ref, provisional, source_version, representation_px FROM ext_subject_alias "
          "WHERE extension_id=?1 AND connection_id=?2 AND subject_uri=?3 "
          "AND (connection_id<>'' OR public_content=content_id)"
        : "SELECT content_id, artwork_ref, provisional, source_version, representation_px FROM ext_ref_alias "
          "WHERE extension_id=?1 AND connection_id=?2 AND artwork_ref=?3 "
          "AND (connection_id<>'' OR public_content=content_id)";
    StmtGuard st;
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) return std::nullopt;
    bindText(st.stmt, 1, request.extensionId);
    bindText(st.stmt, 2, request.connectionId);
    bindText(st.stmt, 3, key);
    if (sqlite3_step(st.stmt) != SQLITE_ROW) return std::nullopt;
    AliasRow row{columnText(st.stmt, 0), columnText(st.stmt, 1), sqlite3_column_int(st.stmt, 2) != 0,
                 static_cast<std::uint64_t>(sqlite3_column_int64(st.stmt, 3)), sqlite3_column_int(st.stmt, 4)};
    if (!isValidSha256Hex(row.contentId)) return std::nullopt;
    return row;
}

bool ArtworkStore::putAliasLocked(AliasKind kind, const ExtensionRequest &request,
                                  const std::string &contentId, int representationPx, bool revalidated)
{
    const bool subject = kind == AliasKind::Subject;
    const auto &key = subject ? request.subjectUri : request.artworkRef;
    if (key.empty()) return true;
    if (!persistent_ || !db_ || request.extensionId.empty() || !isValidSha256Hex(contentId)) return false;
    AliasRow next{contentId, request.artworkRef, request.provisional, request.sourceVersion, representationPx};
    if (auto old = lookupAliasLocked(kind, request)) {
        const bool same = old->contentId == contentId;
        const bool stronger = old->provisional && !next.provisional;
        if ((next.provisional && !old->provisional)
            || (old->sourceVersion > next.sourceVersion && (!stronger || next.sourceVersion))) return true;

        if (same) {
            if (next.sourceRef.empty()) next.sourceRef = old->sourceRef;
            if (next.representationPx <= 0) next.representationPx = old->representationPx;
            next.sourceVersion = std::max(next.sourceVersion, old->sourceVersion);
        } else if (!stronger && next.sourceVersion == old->sourceVersion
                   && (next.sourceRef.empty() || old->sourceRef.empty() || next.sourceRef == old->sourceRef)
                   && ((old->representationPx > 0 && next.representationPx > 0
                        && old->representationPx > next.representationPx)
                       || (!revalidated && maxAvailableTierLocked(old->contentId) > maxAvailableTierLocked(contentId)))) {
            // Fill an unknown locator without downgrading the live representation.
            if (!old->sourceRef.empty() || next.sourceRef.empty()) return true;
            next = *old;
            next.sourceRef = request.artworkRef;
        }
    }
    const char *sql = subject
        ? "INSERT INTO ext_subject_alias "
          "(extension_id,connection_id,subject_uri,content_id,provisional,source_version,representation_px,"
          "updated_at,public_content,source_ref) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9,?10) "
          "ON CONFLICT(extension_id,connection_id,subject_uri) DO UPDATE SET "
          "content_id=excluded.content_id,provisional=excluded.provisional,source_version=excluded.source_version,"
          "representation_px=excluded.representation_px,updated_at=excluded.updated_at,"
          "public_content=excluded.public_content,source_ref=excluded.source_ref"
        : "INSERT INTO ext_ref_alias "
          "(extension_id,connection_id,artwork_ref,content_id,provisional,source_version,representation_px,"
          "updated_at,public_content) VALUES (?1,?2,?3,?4,?5,?6,?7,?8,?9) "
          "ON CONFLICT(extension_id,connection_id,artwork_ref) DO UPDATE SET "
          "content_id=excluded.content_id,provisional=excluded.provisional,source_version=excluded.source_version,"
          "representation_px=excluded.representation_px,updated_at=excluded.updated_at,"
          "public_content=excluded.public_content";
    StmtGuard st;
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) return false;
    bindText(st.stmt, 1, request.extensionId);
    bindText(st.stmt, 2, request.connectionId);
    bindText(st.stmt, 3, key);
    bindText(st.stmt, 4, next.contentId);
    sqlite3_bind_int(st.stmt, 5, next.provisional);
    sqlite3_bind_int64(st.stmt, 6, static_cast<sqlite3_int64>(next.sourceVersion));
    sqlite3_bind_int(st.stmt, 7, next.representationPx);
    sqlite3_bind_int64(st.stmt, 8, nowEpochSeconds());
    bindText(st.stmt, 9, request.connectionId.empty() ? next.contentId : std::string{});
    if (subject) bindText(st.stmt, 10, next.sourceRef);
    return sqlite3_step(st.stmt) == SQLITE_DONE;
}

void ArtworkStore::publishExtension(const ExtensionRequest &request, const std::string &contentId,
                                    int representationPx, bool revalidated)
{
    const auto id = toLowerAscii(contentId);
    std::scoped_lock lock(dbMutex_);
    if (!isValidSha256Hex(id) || !maxAvailableTierLocked(id)) return;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) return;
    if (!putAliasLocked(AliasKind::Ref, request, id, representationPx, revalidated)
        || !putAliasLocked(AliasKind::Subject, request, id, representationPx, revalidated)
        || sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

void ArtworkStore::invalidateExtension(const ExtensionRequest &request, const std::string &expectedContentId)
{
    const auto id = toLowerAscii(expectedContentId);
    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || !db_ || request.extensionId.empty() || !isValidSha256Hex(id)) return;
    for (const bool subject : {true, false}) {
        const auto &key = subject ? request.subjectUri : request.artworkRef;
        if (key.empty()) continue;
        const char *sql = subject
            ? "DELETE FROM ext_subject_alias WHERE extension_id=?1 AND connection_id=?2 AND subject_uri=?3 "
              "AND content_id=?4 AND (?5='' OR source_ref=?5) AND (?6=0 OR source_version=?6)"
            : "DELETE FROM ext_ref_alias WHERE extension_id=?1 AND connection_id=?2 AND artwork_ref=?3 "
              "AND content_id=?4 AND (?6=0 OR source_version=?6)";
        StmtGuard st;
        if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) != SQLITE_OK) continue;
        bindText(st.stmt, 1, request.extensionId);
        bindText(st.stmt, 2, request.connectionId);
        bindText(st.stmt, 3, key);
        bindText(st.stmt, 4, id);
        if (subject) bindText(st.stmt, 5, request.artworkRef);
        sqlite3_bind_int64(st.stmt, 6, static_cast<sqlite3_int64>(request.sourceVersion));
        sqlite3_step(st.stmt);
    }
}

std::string ArtworkStore::resolveFolderArtPath(
    const std::string &dirPath, bool forceCheck, const std::function<void(const std::string &)> &watch)
{
    if (dirPath.empty()) return {};
    struct stat dirStat{};
    if (::stat(dirPath.c_str(), &dirStat) != 0 || !S_ISDIR(dirStat.st_mode)) return {};
    const std::int64_t dirMtimeNs = statMtimeNs(dirStat);
    const std::string liveDirIdentity = sourceIdentity(dirPath, dirStat);
    const std::string prefix = liveDirIdentity + ";";

    if (!forceCheck) {
        std::optional<FolderProbeRow> cached;
        {
            std::scoped_lock lock(dbMutex_);
            cached = lookupFolderProbeLocked(dirPath);
        }
        const auto sep = cached ? cached->subdirsDigest.find(';') : std::string::npos;
        if (cached && cached->dirMtimeNs == dirMtimeNs && sep != std::string::npos
            && sourceIdentityMatchesPersisted(
                std::string_view(cached->subdirsDigest).substr(0, sep), liveDirIdentity, dirStat)
            && verifySubdirsDigestLive(dirPath, std::string_view(cached->subdirsDigest).substr(sep + 1), watch)) {
            if (cached->resolvedPath.empty()) {
                std::scoped_lock slock(statsMutex_);
                ++stats_.folderProbeCacheHits;
                return {};
            }
            struct stat fileSt{};
            if (!isAppleDoubleName(std::filesystem::path(cached->resolvedPath).filename().native())
                && ::stat(cached->resolvedPath.c_str(), &fileSt) == 0 && S_ISREG(fileSt.st_mode)
                && ::access(cached->resolvedPath.c_str(), R_OK) == 0) {
                std::scoped_lock slock(statsMutex_);
                ++stats_.folderProbeCacheHits;
                return cached->resolvedPath;
            }
        }
    }

    {
        std::scoped_lock slock(statsMutex_);
        ++stats_.folderProbeCount;
    }
    auto [resolvedPath, subdirsDigest] = probeFolderArtOnDisk(dirPath, watch);
    if (resolvedPath.empty() && hasUnreadableImage(dirPath)) return {};
    {
        std::scoped_lock lock(dbMutex_);
        upsertFolderProbeLocked(dirPath, dirMtimeNs, prefix + subdirsDigest, resolvedPath, nowEpochSeconds());
    }
    return resolvedPath;
}

bool ArtworkStore::writeRenditionAtomic(const std::string &contentId, const EncodedRendition &rendition,
                                        std::string &relPathOut, std::string &absPathOut)
{
    if (contentId.size() < 2 || rendition.bytes.empty()) return false;
    const std::string shard = contentId.substr(0, 2);
    const std::string shardDir = joinPath(storeDir_, shard);
    if (!ensureDirMode0700(shardDir)) return false;

    relPathOut = renditionRelPath(contentId, rendition.tier, rendition.format);
    absPathOut = joinPath(storeDir_, relPathOut);

    const std::uint64_t seq = tmpSeq_.fetch_add(1, std::memory_order_relaxed);
    const std::string tmpPath = joinPath(
        shardDir, ".tmp." + contentId + "-" + std::to_string(rendition.tier) + "." + std::to_string(seq));

    const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const bool written = writeAllFd(fd, rendition.bytes);
    const bool closed = (::close(fd) == 0);
    if (!written || !closed) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    if (::rename(tmpPath.c_str(), absPathOut.c_str()) != 0) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

ResolveResult ArtworkStore::makeReadyResult(const RenditionRow &row, bool newlyMaterialized, bool readBytes) const
{
    ResolveResult res;
    res.status = ResolveStatus::Ready;
    res.contentId = row.contentId;
    res.tier = row.tier;
    res.width = row.tier;
    res.height = row.tier;
    res.format = row.format;
    res.opaque = row.opaque;
    res.avgRgb = row.avgRgb;
    res.path = joinPath(storeDir_, row.relPath);
    res.newlyMaterialized = newlyMaterialized;
    if (readBytes) {
        res.bytes = readRegularFileBytes(res.path, kMaxEncodedFileBytes);
        if (res.bytes.empty()) {
            res.status = ResolveStatus::TransientMissing;
            res.path.clear();
        }
    }
    return res;
}

ResolveResult ArtworkStore::materializeOrHitContent(const std::string &contentId,
                                                    std::span<const std::uint8_t> sourceBytes,
                                                    int requestedTier,
                                                    bool isExtensionDelivery,
                                                    std::uint64_t jobClearEpoch,
                                                    bool readBytes)
{
    if (!isValidSha256Hex(contentId)) {
        return {};
    }
    // The image exists. Failing to store a rendition says nothing about it.
    ResolveResult notStored;
    notStored.status = ResolveStatus::TransientMissing;

    // 1. Check which canonical tiers (<= requestedTier) are missing.
    std::vector<int> missingTiers;
    std::optional<RenditionRow> existingRequested;
    {
        std::scoped_lock lock(dbMutex_);
        if (!persistent_) return notStored;
        existingRequested = findRenditionLocked(contentId, requestedTier);
        if (existingRequested && !fileExistsNonEmpty(joinPath(storeDir_, existingRequested->relPath))) {
            existingRequested.reset();
        }
        missingTiers = missingCanonicalTiersLocked(contentId, requestedTier);
        if (existingRequested && missingTiers.empty()) {
            touchRenditionLocked(contentId, requestedTier, isExtensionDelivery, nowEpochSeconds());
            return makeReadyResult(*existingRequested, false, readBytes);
        }
    }

    if (sourceBytes.empty()) {
        // Cannot decode without source bytes; if requested tier exists, still serve it.
        if (existingRequested) {
            std::scoped_lock lock(dbMutex_);
            touchRenditionLocked(contentId, requestedTier, isExtensionDelivery, nowEpochSeconds());
            return makeReadyResult(*existingRequested, false, readBytes);
        }
        return {};
    }

    // 2. Single-decode source image ONCE off the DB lock.
    const RawImage decoded = decodeSourceBytes(sourceBytes, requestedTier);
    if (!decoded.valid()) return {};
    {
        std::scoped_lock slock(statsMutex_);
        ++stats_.decodeCount;
    }

    // 3. Emit every missing canonical tier (<= requestedTier).
    const std::vector<EncodedRendition> emitted = encodeTiers(decoded, missingTiers);
    if (emitted.empty()) return {};
    {
        std::scoped_lock slock(statsMutex_);
        stats_.encodeCount += emitted.size();
    }

    // 4. Write all emitted renditions atomically (tmp + rename, NO fsync).
    std::vector<EncodedRendition> written;
    std::vector<std::string> relPaths;
    std::vector<std::string> absPaths;
    written.reserve(emitted.size());
    relPaths.reserve(emitted.size());
    absPaths.reserve(emitted.size());

    // Keep the sweep out of the interval between file rename and index commit.
    {
        std::scoped_lock lock(dbMutex_);
        ++publishing_[contentId];
    }
    const auto finishPublishing = [this, &contentId](void *) {
        std::scoped_lock lock(dbMutex_);
        if (--publishing_.at(contentId) == 0) publishing_.erase(contentId);
    };
    const std::unique_ptr<void, decltype(finishPublishing)> guard(this, finishPublishing);

    for (const EncodedRendition &r : emitted) {
        std::string rel, abs;
        if (writeRenditionAtomic(contentId, r, rel, abs)) {
            written.push_back(r);
            relPaths.push_back(std::move(rel));
            absPaths.push_back(std::move(abs));
        }
    }

    // Guard against concurrent clear() invalidating this in-flight decode.
    if (clearEpoch_.load(std::memory_order_acquire) != jobClearEpoch) {
        for (const std::string &abs : absPaths) ::unlink(abs.c_str());
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        return sup;
    }

    if (written.empty()) return notStored;

    // 5. Commit metadata rows and enforce unified pool budget via LRU eviction.
    std::optional<RenditionRow> finalRow;
    {
        std::scoped_lock lock(dbMutex_);
        if (clearEpoch_.load(std::memory_order_acquire) != jobClearEpoch) {
            for (const std::string &abs : absPaths) ::unlink(abs.c_str());
            ResolveResult sup;
            sup.status = ResolveStatus::Superseded;
            return sup;
        }
        const std::int64_t nowSec = nowEpochSeconds();
        upsertRenditionsLocked(contentId, written, relPaths, isExtensionDelivery, nowSec);
        finalRow = findRenditionLocked(contentId, requestedTier);
        evictIfOverBudgetLocked(contentId);
    }

    if (finalRow && fileExistsNonEmpty(joinPath(storeDir_, finalRow->relPath))) {
        const bool newlyMaterialized = !existingRequested.has_value();
        if (readBytes) {
            for (EncodedRendition &r : written) {
                if (r.tier == requestedTier && !r.bytes.empty()) {
                    ResolveResult res = makeReadyResult(*finalRow, newlyMaterialized, false);
                    res.bytes = std::move(r.bytes);
                    return res;
                }
            }
        }
        return makeReadyResult(*finalRow, newlyMaterialized, readBytes);
    }
    return notStored;
}

void ArtworkStore::executeLocalResolve(const Job &job, ResolveResult &out)
{
    const auto dir = localDirectory(job.directory, job.filePath);
    auto &state = *localValidation_;
    // Serialize selection and publication for tracks that may share a sidecar.
    // A follower can reuse the leader's evidence even across distinct job keys.
    std::scoped_lock albumLock(state.albumLocks[std::hash<std::string>{}(dir) % state.albumLocks.size()]);
    const auto current = state.current(dir, job.filePath);
    if (current && !job.forceCheck) {
        {
            std::scoped_lock lock(statsMutex_);
            ++stats_.folderProbeCacheHits;
        }
        if (current->contentId.empty()) {
            out.status = ResolveStatus::DefinitiveMissing;
            return;
        }
        std::scoped_lock lock(dbMutex_);
        const auto rend = findRenditionLocked(current->contentId, job.tier);
        if (rend && fileExistsNonEmpty(joinPath(storeDir_, rend->relPath))) {
            touchRenditionLocked(current->contentId, job.tier, false, nowEpochSeconds());
            out = makeReadyResult(*rend, false, job.readBytes);
            out.localSourceKind = current->kind;
            out.localSourcePath = current->sourcePath;
            return;
        }
    }

    {
        std::scoped_lock lock(statsMutex_);
        ++stats_.localValidationCount;
    }
    LocalValidation::Observation obs;
    obs.directory = dir;
    auto watch = [&](const std::string &path) { state.watch(obs, path); };
    if (!dir.empty()) watch(dir);
    obs.shared = readLocalSource(job, dir, out, watch);
    std::scoped_lock lock(state.mutex);
    if (job.clearEpoch != clearEpoch_.load(std::memory_order_acquire)) {
        out = {};
        out.status = ResolveStatus::Superseded;
        return;
    }
    if (out.status == ResolveStatus::Ready || out.status == ResolveStatus::DefinitiveMissing) {
        obs.contentId = out.contentId;
        obs.kind = out.localSourceKind;
        obs.sourcePath = out.localSourcePath;
        if (!state.rememberLocked(dir, job.filePath, std::move(obs))) {
            out = {};
            out.status = ResolveStatus::TransientMissing;
        }
    }
}

bool ArtworkStore::readLocalSource(const Job &job, const std::string &dir, ResolveResult &out,
                                    const std::function<void(const std::string &)> &watch)
{
    const int tier = job.tier;
    // Helper: try resolving a single source (folder image file or embedded audio file).
    auto trySource = [&](const std::string &sourceKey, const std::string &fsPath, bool isEmbedded) -> bool {
        watch(fsPath);
        struct stat st{};
        if (::stat(fsPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || ::access(fsPath.c_str(), R_OK) != 0) {
            return false;
        }
        const std::int64_t mtimeNs = statMtimeNs(st);
        const std::int64_t fileSize = static_cast<std::int64_t>(st.st_size);
        const auto identity = sourceIdentity(fsPath, st);

        // Fast path: check source_alias without reading file / invoking TagLib.
        if (!job.forceCheck) {
            std::optional<SourceAliasRow> alias;
            {
                std::scoped_lock lock(dbMutex_);
                alias = lookupSourceAliasLocked(sourceKey);
            }
            if (alias && alias->mtimeNs == mtimeNs && alias->fileSize == fileSize
                && sourceIdentityMatchesPersisted(alias->identity, identity, st)) {
                if (alias->contentId.empty()) {
                    // The absence of an embedded image is tied to this source identity.
                    return false;
                }
                std::scoped_lock lock(dbMutex_);
                auto rend = findRenditionLocked(alias->contentId, tier);
                if (rend && fileExistsNonEmpty(joinPath(storeDir_, rend->relPath))) {
                    touchRenditionLocked(alias->contentId, tier, false, nowEpochSeconds());
                    out = makeReadyResult(*rend, false, job.readBytes);
                    out.localSourceKind = isEmbedded ? LocalArtSourceKind::Embedded : LocalArtSourceKind::Sidecar;
                    out.localSourcePath = fsPath;
                    return true;
                }
            }
        }

        // A file that cannot be opened right now, with too many files open or a
        // network drive away, says nothing about its cover.
        const int fd = ::open(fsPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0 && errno != EACCES && errno != EPERM) {
            out.status = ResolveStatus::TransientMissing;
            return true;
        }
        if (fd >= 0) ::close(fd);

        // Cold path (or missing higher tier): read original bytes and hash SHA-256.
        const auto pictures = isEmbedded ? embeddedPictures(fsPath) : std::vector<EmbeddedPicture>{};
        std::vector<std::uint8_t> raw = !pictures.empty() ? pictures.front().bytes()
            : isEmbedded ? std::vector<std::uint8_t>{}
                         : readRegularFileBytes(fsPath, kMaxEncodedFileBytes);
        struct stat after{};
        if (::stat(fsPath.c_str(), &after) != 0
            || after.st_dev != st.st_dev || after.st_ino != st.st_ino
            || after.st_ctim.tv_sec != st.st_ctim.tv_sec || after.st_ctim.tv_nsec != st.st_ctim.tv_nsec
            || statMtimeNs(after) != mtimeNs || after.st_size != st.st_size) {
            out.status = ResolveStatus::TransientMissing;
            return true;
        }
        if (raw.empty()) {
            if (isEmbedded) {
                std::scoped_lock lock(dbMutex_);
                upsertSourceAliasLocked(sourceKey, mtimeNs, fileSize, identity, "", nowEpochSeconds());
            }
            return false;
        }

        for (std::size_t next = 1;; ++next) {
            const std::string contentId = sha256Hex(raw);
            {
                std::scoped_lock lock(dbMutex_);
                upsertSourceAliasLocked(sourceKey, mtimeNs, fileSize, identity, contentId, nowEpochSeconds());
            }

            ResolveResult res = materializeOrHitContent(
                contentId, raw, tier, /*isExtensionDelivery=*/false, job.clearEpoch, job.readBytes);
            if (res.status != ResolveStatus::DefinitiveMissing) {
                if (res.status == ResolveStatus::Ready) {
                    res.localSourceKind = isEmbedded ? LocalArtSourceKind::Embedded : LocalArtSourceKind::Sidecar;
                    res.localSourcePath = fsPath;
                }
                out = std::move(res);
                return true;
            }
            if (next >= pictures.size()) return false;
            raw = pictures[next].bytes();
        }
    };

    // 1. Folder art first (preferred, shared across all tracks in album dir).
    std::string folderImg;
    if (!dir.empty()) {
        folderImg = resolveFolderArtPath(dir, job.forceCheck, watch);
        if (!folderImg.empty() && trySource("file:" + folderImg, folderImg, /*isEmbedded=*/false)) {
            return true;
        }
    }

    // 2. Embedded art fallback (TagLib PICTURE).
    if (!job.filePath.empty()) {
        // The key names the selection rule, so a row can never answer for another rule's choice.
        if (trySource("embedded-cover:" + job.filePath, job.filePath, /*isEmbedded=*/true)) {
            return false;
        }
    }

    // 3. The chosen image is empty or damaged. Another one beside it may be fine.
    if (!folderImg.empty()) {
        constexpr std::size_t kMaxAlternatives = 8;
        const std::filesystem::path chosen(folderImg);
        const auto hint = normalizedArtName(std::filesystem::path(dir).filename().string(), false);
        auto alternatives = rankedImagesInDir(chosen.parent_path().string(), hint);
        std::erase(alternatives, folderImg);
        if (alternatives.size() > kMaxAlternatives) alternatives.resize(kMaxAlternatives);
        for (const std::string &image : alternatives) {
            if (trySource("file:" + image, image, /*isEmbedded=*/false)) return false;
        }
    }

    // 4. Classify miss: definitive if target file/dir exists and is readable, transient otherwise.
    struct stat fSt{}, dSt{};
    const bool hasFile = !job.filePath.empty();
    const bool hasDir = !dir.empty();
    const bool filePresent = hasFile && ::stat(job.filePath.c_str(), &fSt) == 0 && S_ISREG(fSt.st_mode);
    const bool dirPresent = hasDir && ::stat(dir.c_str(), &dSt) == 0 && S_ISDIR(dSt.st_mode);
    const bool fileOk = !hasFile || (filePresent && ::access(job.filePath.c_str(), R_OK) == 0);
    const bool dirOk = !hasDir || (dirPresent && ::access(dir.c_str(), R_OK | X_OK) == 0);
    const bool definitive = (filePresent || dirPresent) && fileOk && dirOk
        && !(hasDir && hasUnreadableImage(dir));

    out = {};
    out.status = definitive ? ResolveStatus::DefinitiveMissing : ResolveStatus::TransientMissing;
    return false;
}

void ArtworkStore::executeExtensionLookup(const Job &job, ResolveResult &out)
{
    out = {};
    out.status = ResolveStatus::DefinitiveMissing;

    const ExtensionRequest request{job.extensionId, job.connectionId, {}, job.artworkRef, job.sha256Hex};
    std::scoped_lock lock(dbMutex_);
    const auto hit = selectExtensionLocked(request, job.tier, false).probe;
    if (!hit.hit) return;
    if (const auto row = findRenditionLocked(hit.contentId, job.tier)) {
        touchRenditionLocked(hit.contentId, job.tier, true, nowEpochSeconds());
        out = makeReadyResult(*row, false, job.readBytes);
    }
}

void ArtworkStore::executeExtensionIngest(const Job &job, ResolveResult &out)
{
    out = {};
    out.status = ResolveStatus::TransientMissing;
    if (job.rawBytes.empty()) return;

    const std::string contentId = sha256Hex(job.rawBytes);
    if (!job.sha256Hex.empty()) {
        const std::string expected = toLowerAscii(job.sha256Hex);
        if (isValidSha256Hex(expected) && expected != contentId) {
            return;
        }
    }

    ResolveResult res = materializeOrHitContent(
        contentId, job.rawBytes, job.tier, /*isExtensionDelivery=*/true, job.clearEpoch, job.readBytes);
    if (res.status == ResolveStatus::Ready) {
        if (!job.extAliases.empty() && !res.contentId.empty()) {
            std::scoped_lock lock(dbMutex_);
            if (persistent_ && db_ != nullptr
                && clearEpoch_.load(std::memory_order_acquire) == job.clearEpoch) {
                for (const auto &req : job.extAliases) {
                    // A supplied subject declares the image owner independently
                    // of the active transport. Ref-only calls declare it directly.
                    const auto &owner = req.subjectUri.empty() ? req.connectionId : req.subjectConnectionId;
                    const ExtensionRequest request{req.extensionId, owner, req.subjectUri,
                                                   req.artworkRef, {}, req.subjectProvisional};
                    putAliasLocked(AliasKind::Ref, request, res.contentId, 0);
                    putAliasLocked(AliasKind::Subject, request, res.contentId, 0);
                }
            }
        }
        out = std::move(res);
    } else if (res.status == ResolveStatus::Superseded) {
        out = std::move(res);
    }
}

void ArtworkStore::executeTrimBudget()
{
    std::scoped_lock lock(dbMutex_);
    evictIfOverBudgetLocked({});
}

void ArtworkStore::executeLegacyCleanup()
{
    if (!cacheDir_.empty()) {
        // Disposable migration: unlink legacy artwork.sqlite* and remove artwork-files/ asynchronously.
        for (const char *suffix : {"artwork.sqlite", "artwork.sqlite-wal", "artwork.sqlite-shm", "artwork.sqlite-journal"}) {
            const std::string p = joinPath(cacheDir_, suffix);
            ::unlink(p.c_str());
        }
        const std::string legacyFilesDir = joinPath(cacheDir_, "artwork-files");
        std::error_code ec;
        if (std::filesystem::exists(legacyFilesDir, ec)) {
            std::filesystem::remove_all(legacyFilesDir, ec);
        }
    }
    std::scoped_lock slock(statsMutex_);
    stats_.legacyCleanupDone = true;
}

// Bound rows examined as well as rows deleted, even when every alias is live.
// Each pass has a fixed upper bound so continued ingestion cannot prolong it.
bool ArtworkStore::pruneAliasesLocked(std::array<PruneCursor, 4> &cursors)
{
    if (!persistent_ || !db_) return false;
    struct Rule {
        const char *table;
        const char *expired;
    };
    static constexpr Rule rules[]{
        {"ext_ref_alias", "(connection_id='' AND public_content<>content_id) OR "
                          "NOT EXISTS(SELECT 1 FROM renditions r WHERE r.content_id=ext_ref_alias.content_id)"},
        {"ext_subject_alias", "(connection_id='' AND public_content<>content_id) OR "
                              "NOT EXISTS(SELECT 1 FROM renditions r WHERE r.content_id=ext_subject_alias.content_id)"},
        // Source aliases precede publication, and empty IDs cache negative embedded probes.
        {"source_alias", "updated_at<?3 AND NOT EXISTS("
                         "SELECT 1 FROM renditions r WHERE r.content_id=source_alias.content_id)"},
        {"folder_probe", "updated_at<?3 AND NOT EXISTS("
                         "SELECT 1 FROM source_alias WHERE source_key='file:'||folder_probe.resolved_path)"},
    };
    std::uint64_t removed = 0;
    bool more = false;
    for (std::size_t i = 0; i < cursors.size(); ++i) {
        auto &[after, through] = cursors[i];
        const auto &[table, expired] = rules[i];
        if (!through) {
            StmtGuard last;
            const auto sql = std::string("SELECT COALESCE(MAX(rowid),0) FROM ") + table;
            if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &last.stmt, nullptr) != SQLITE_OK
                || sqlite3_step(last.stmt) != SQLITE_ROW) continue;
            through = sqlite3_column_int64(last.stmt, 0);
        }
        if (after >= through) continue;
        const auto page = std::string("SELECT MAX(rowid) FROM (SELECT rowid FROM ") + table
            + " WHERE rowid>?1 AND rowid<=?2 ORDER BY rowid LIMIT ?3)";
        StmtGuard bound;
        if (sqlite3_prepare_v2(db_, page.c_str(), -1, &bound.stmt, nullptr) != SQLITE_OK) continue;
        sqlite3_bind_int64(bound.stmt, 1, after);
        sqlite3_bind_int64(bound.stmt, 2, through);
        sqlite3_bind_int(bound.stmt, 3, kSweepBatch);
        if (sqlite3_step(bound.stmt) != SQLITE_ROW) continue;
        const auto end = sqlite3_column_int64(bound.stmt, 0);
        if (end <= after) {
            after = through;
            continue;
        }
        sqlite3_reset(bound.stmt);
        const auto sql = std::string("DELETE FROM ") + table + " WHERE rowid>?1 AND rowid<=?2 AND (" + expired + ")";
        StmtGuard del;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &del.stmt, nullptr) != SQLITE_OK) continue;
        sqlite3_bind_int64(del.stmt, 1, after);
        sqlite3_bind_int64(del.stmt, 2, end);
        if (sqlite3_bind_parameter_count(del.stmt) == 3)
            sqlite3_bind_int64(del.stmt, 3, nowEpochSeconds() - kThirtyDaysSeconds);
        if (sqlite3_step(del.stmt) == SQLITE_DONE) removed += sqlite3_changes(db_);
        after = end;
        more |= after < through;
    }
    std::scoped_lock slock(statsMutex_);
    stats_.staleAliasesPurged += removed;
    return more;
}

void ArtworkStore::executeStartupSweep()
{
    struct Entry {
        std::int64_t rowid;
        std::string path;
        std::int64_t access;
        std::int64_t bytes;
    };
    std::int64_t cursor = 0;
    std::int64_t through = 0;
    {
        std::scoped_lock lock(dbMutex_);
        if (!persistent_ || !db_) return;
        StmtGuard last;
        if (sqlite3_prepare_v2(db_, "SELECT MAX(rowid) FROM renditions", -1, &last.stmt, nullptr) != SQLITE_OK
            || sqlite3_step(last.stmt) != SQLITE_ROW) return;
        through = sqlite3_column_int64(last.stmt, 0);
    }

    // Bound the common-case path cache. Overflow uses indexed lookups, just
    // like concurrent publications that postdate the sweep snapshot.
    constexpr std::size_t kMaxLivePaths = 65536;
    std::unordered_set<std::string> livePaths;
    std::uint64_t stale = 0;
    std::uint64_t batches = 0;
    while (cursor < through) {
        if (abandonSweep_.load(std::memory_order_relaxed)) return;
        std::vector<Entry> entries;
        {
            std::scoped_lock lock(dbMutex_);
            StmtGuard st;
            if (sqlite3_prepare_v2(db_, "SELECT rowid,rel_path,last_access,bytes FROM renditions "
                                        "WHERE rowid>?1 AND rowid<=?2 ORDER BY rowid LIMIT ?3",
                                   -1, &st.stmt, nullptr) != SQLITE_OK) return;
            sqlite3_bind_int64(st.stmt, 1, cursor);
            sqlite3_bind_int64(st.stmt, 2, through);
            sqlite3_bind_int(st.stmt, 3, kSweepBatch);
            while (sqlite3_step(st.stmt) == SQLITE_ROW) {
                cursor = sqlite3_column_int64(st.stmt, 0);
                entries.push_back({cursor, columnText(st.stmt, 1), sqlite3_column_int64(st.stmt, 2),
                                   sqlite3_column_int64(st.stmt, 3)});
            }
        }
        if (entries.empty()) break;
        ++batches;
        // The potentially cold filesystem traversal runs outside the database lock.
        std::erase_if(entries, [&](const Entry &entry) {
            if (entry.path.empty() || !fileExistsNonEmpty(joinPath(storeDir_, entry.path))) return false;
            if (livePaths.size() < kMaxLivePaths) livePaths.insert(entry.path);
            return true;
        });
        if (entries.empty()) continue;

        std::scoped_lock lock(dbMutex_);
        StmtGuard del;
        if (sqlite3_prepare_v2(db_, "DELETE FROM renditions WHERE rowid=?1 AND rel_path=?2 AND last_access=?3",
                               -1, &del.stmt, nullptr) != SQLITE_OK) continue;
        if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) continue;
        std::int64_t bytes = 0;
        std::int64_t count = 0;
        for (const auto &entry : entries) {
            sqlite3_reset(del.stmt);
            sqlite3_bind_int64(del.stmt, 1, entry.rowid);
            bindText(del.stmt, 2, entry.path);
            sqlite3_bind_int64(del.stmt, 3, entry.access);
            if (sqlite3_step(del.stmt) == SQLITE_DONE && sqlite3_changes(db_)) {
                ++count;
                bytes += entry.bytes;
            }
        }
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK) {
            stale += count;
            poolBytes_ -= bytes;
            entryCount_ -= count;
        } else {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        }
    }

    std::array<PruneCursor, 4> cursors{};
    for (;;) {
        if (abandonSweep_.load(std::memory_order_relaxed)) return;
        std::scoped_lock lock(dbMutex_);
        if (!pruneAliasesLocked(cursors)) break;
    }

    // Canonical filenames contain the digest, so each check uses the rendition
    // primary key without retaining every historical path or scanning the index.
    std::uint64_t orphansRemoved = 0;
    std::error_code ec;
    const auto nowTime = std::time(nullptr);
    StmtGuard chk;
    {
        std::scoped_lock lock(dbMutex_);
        if (sqlite3_prepare_v2(db_, "SELECT 1 FROM renditions WHERE content_id=?1 AND rel_path=?2",
                               -1, &chk.stmt, nullptr) != SQLITE_OK) return;
    }
    for (const auto &shard : std::filesystem::directory_iterator(storeDir_, ec)) {
        if (!shard.is_directory(ec) || shard.is_symlink(ec)) continue;
        for (const auto &file : std::filesystem::directory_iterator(shard.path(), ec)) {
            if (abandonSweep_.load(std::memory_order_relaxed)) return;
            if (!file.is_regular_file(ec)) continue;
            const auto name = file.path().filename().string();
            if (name.starts_with(".tmp.")) {
                struct stat st{};
                if (::stat(file.path().c_str(), &st) == 0 && nowTime - st.st_mtime > 60
                    && ::unlink(file.path().c_str()) == 0) ++orphansRemoved;
                continue;
            }
            const auto rel = shard.path().filename().string() + "/" + name;
            if (livePaths.contains(rel)) continue;
            const auto id = name.substr(0, 64);
            if (!isValidSha256Hex(id) || name.size() <= 64 || name[64] != '-') continue;
            std::scoped_lock lock(dbMutex_);
            if (publishing_.contains(id)) continue;
            bindText(chk.stmt, 1, id);
            bindText(chk.stmt, 2, rel);
            const bool unindexed = sqlite3_step(chk.stmt) == SQLITE_DONE;
            sqlite3_reset(chk.stmt);
            if (unindexed && ::unlink(file.path().c_str()) == 0) ++orphansRemoved;
        }
    }

    {
        std::scoped_lock lock(dbMutex_);
        evictIfOverBudgetLocked({});
    }
    std::scoped_lock slock(statsMutex_);
    stats_.staleRowsPurged += stale;
    stats_.sweepBatches += batches;
    stats_.orphanFilesRemoved += orphansRemoved;
    stats_.startupSweepDone = true;
}

void ArtworkStore::workerLoop()
{
    for (;;) {
        Job job;
        {
            std::unique_lock lock(queueMutex_);
            queueCv_.wait(lock, [this] { return stopping_ || !pendingJobs_.empty(); });
            if (stopping_ && pendingJobs_.empty()) return;

            // Select highest-priority (lowest Priority enum value), oldest seq job.
            auto best = std::min_element(
                pendingJobs_.begin(), pendingJobs_.end(),
                [](const Job &a, const Job &b) {
                    if (a.priority != b.priority) {
                        return static_cast<std::uint8_t>(a.priority) < static_cast<std::uint8_t>(b.priority);
                    }
                    return a.seq < b.seq;
                });
            job = std::move(*best);
            pendingJobs_.erase(best);
            ++activeWorkers_;
        }

        ResolveResult result;
        switch (job.kind) {
        case JobKind::LocalResolve:
            executeLocalResolve(job, result);
            break;
        case JobKind::ExtensionLookup:
            executeExtensionLookup(job, result);
            break;
        case JobKind::ExtensionIngest:
            executeExtensionIngest(job, result);
            break;
        case JobKind::TrimBudget:
            executeTrimBudget();
            break;
        case JobKind::LegacyCleanup:
            executeLegacyCleanup();
            break;
        case JobKind::StartupSweep:
            executeStartupSweep();
            break;
        }

        for (auto &w : job.waiters) {
            if (!w.callback) continue;
            if (job.waiters.size() == 1) {
                if (w.readBytes && result.status == ResolveStatus::Ready && result.bytes.empty() && !result.path.empty()) {
                    result.bytes = readRegularFileBytes(result.path, kMaxEncodedFileBytes);
                }
                w.callback(std::move(result));
            } else {
                ResolveResult copy = result;
                if (w.readBytes && copy.status == ResolveStatus::Ready && copy.bytes.empty() && !copy.path.empty()) {
                    copy.bytes = readRegularFileBytes(copy.path, kMaxEncodedFileBytes);
                } else if (!w.readBytes) {
                    copy.bytes.clear();
                }
                w.callback(std::move(copy));
            }
        }

        {
            std::scoped_lock lock(queueMutex_);
            --activeWorkers_;
            if (activeWorkers_ == 0 && pendingJobs_.empty()) {
                idleCv_.notify_all();
            }
        }
    }
}

JobId ArtworkStore::enqueueJob(Job job)
{
    ResolveCallback immediateCancel;
    JobId assignedId = 0;
    {
        std::scoped_lock lock(queueMutex_);
        if (stopping_) {
            if (!job.waiters.empty()) immediateCancel = std::move(job.waiters.front().callback);
        } else {
            assignedId = nextJobId_++;
            job.id = assignedId;
            job.seq = nextSeq_++;
            job.clearEpoch = clearEpoch_.load(std::memory_order_acquire);
            if (!job.waiters.empty()) job.waiters.front().id = assignedId;
            for (auto &alias : job.extAliases) alias.waiterId = assignedId;

            // Deduplicate pending jobs by dedupKey (coalescing waiters & promoting priority).
            bool coalesced = false;
            if (!job.dedupKey.empty()) {
                for (Job &existing : pendingJobs_) {
                    if (existing.dedupKey == job.dedupKey && existing.kind == job.kind) {
                        if (static_cast<std::uint8_t>(job.priority) < static_cast<std::uint8_t>(existing.priority)) {
                            existing.priority = job.priority;
                        }
                        if (job.forceCheck) existing.forceCheck = true;
                        if (job.readBytes) existing.readBytes = true;
                        if (existing.rawBytes.empty() && !job.rawBytes.empty()) {
                            existing.rawBytes = std::move(job.rawBytes);
                        }
                        for (auto &w : job.waiters) existing.waiters.push_back(std::move(w));
                        for (auto &a : job.extAliases) existing.extAliases.push_back(std::move(a));
                        coalesced = true;
                        break;
                    }
                }
            }
            if (!coalesced) {
                pendingJobs_.push_back(std::move(job));
            }
            queueCv_.notify_one();
        }
    }
    if (immediateCancel) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        immediateCancel(std::move(sup));
    }
    return assignedId;
}

void ArtworkStore::scheduleMaintenanceJob(JobKind kind)
{
    Job job;
    job.kind = kind;
    job.priority = Priority::Prefetch;
    job.dedupKey = "maint:" + std::to_string(static_cast<int>(kind));
    enqueueJob(std::move(job));
}

std::string ArtworkStore::localJobKey(std::string_view directory, std::string_view filePath, int tier)
{
    std::string out;
    out.reserve(8 + directory.size() + filePath.size() + 12);
    out += "local:";
    out += std::to_string(directory.size());
    out.push_back(':');
    out += directory;
    out.push_back('|');
    out += filePath;
    out.push_back(':');
    out += std::to_string(tier);
    return out;
}

std::string ArtworkStore::extensionLookupJobKey(std::string_view extensionId,
                                                std::string_view connectionId,
                                                std::string_view artworkRef,
                                                std::string_view sha256Hex,
                                                int tier)
{
    std::string out;
    out.reserve(14 + extensionId.size() + connectionId.size() + artworkRef.size() + sha256Hex.size() + 12);
    out += "extlookup:";
    for (const auto part : {extensionId, connectionId, artworkRef, sha256Hex}) {
        out += std::to_string(part.size());
        out.push_back(':');
        out += part;
    }
    out += std::to_string(tier);
    return out;
}

std::string ArtworkStore::extensionIngestJobKey(std::string_view sha256Hex, int tier)
{
    if (sha256Hex.empty()) return {};
    std::string out;
    out.reserve(12 + sha256Hex.size() + 12);
    out += "extingest:";
    out += sha256Hex;
    out.push_back(':');
    out += std::to_string(tier);
    return out;
}

ProbeResult ArtworkStore::probeLocal(std::string_view directory,
                                     std::string_view filePath,
                                     int requestedPx,
                                     bool allowNowPlaying1024) const
{
    const auto current = localValidation_->current(localDirectory(directory, filePath), filePath);
    if (!current || current->contentId.empty()) return {};
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    std::scoped_lock lock(dbMutex_);
    return probeContentIdLocked(current->contentId, tier, false);
}

int ArtworkStore::localChangeDescriptor() const
{
    return localValidation_->fd;
}

void ArtworkStore::drainLocalChanges()
{
    std::scoped_lock lock(localValidation_->mutex);
    localValidation_->drainLocked();
}

std::unordered_set<std::string> ArtworkStore::takeChangedDirectories()
{
    auto &state = *localValidation_;
    std::scoped_lock lock(state.mutex);
    std::unordered_set<std::string> result;
    if (state.changed.empty()) return result;
    for (const auto &[key, obs] : state.observations) {
        if (state.changed.contains(-1) || std::ranges::any_of(obs.watches, [&](const auto &watch) {
                return state.changed.contains(watch.first);
            })) result.insert(obs.directory);
    }
    state.changed.clear();
    return result;
}

bool ArtworkStore::localMissCurrent(std::string_view directory, std::string_view filePath) const
{
    const auto current = localValidation_->current(localDirectory(directory, filePath), filePath);
    return current && current->contentId.empty();
}

ProbeResult ArtworkStore::probeContentIdLocked(const std::string &lowerSha,
                                               int tier,
                                               bool allowLowerTierFallback) const
{
    if (!persistent_ || db_ == nullptr || !isValidSha256Hex(lowerSha)) return {};

    auto rend = findRenditionLocked(lowerSha, tier);
    std::string absPath;
    if (rend) {
        if (rend->relPath.empty()) {
            rend.reset();
        } else {
            absPath = joinPath(storeDir_, rend->relPath);
            if (!fileExistsNonEmpty(absPath)) {
                rend.reset();
                absPath.clear();
            }
        }
    }

    if (!rend && allowLowerTierFallback) {
        // Select the largest live on-disk rendition at or below the requested tier,
        // falling back to the largest live rendition overall when only higher tiers exist.
        StmtGuard st;
        if (sqlite3_prepare_v2(
                db_,
                "SELECT tier, format, rel_path, bytes, opaque, avg_rgb FROM renditions "
                "WHERE content_id = ?1 ORDER BY tier DESC",
                -1, &st.stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(st.stmt, 1, lowerSha.c_str(), static_cast<int>(lowerSha.size()), SQLITE_TRANSIENT);
            std::optional<RenditionRow> bestHigher;
            std::string bestHigherPath;
            while (sqlite3_step(st.stmt) == SQLITE_ROW) {
                const int rowTier = sqlite3_column_int(st.stmt, 0);
                const char *rel = reinterpret_cast<const char *>(sqlite3_column_text(st.stmt, 2));
                if (rel == nullptr || rel[0] == '\0') continue;
                std::string candidatePath = joinPath(storeDir_, rel);
                if (!fileExistsNonEmpty(candidatePath)) continue;

                RenditionRow row;
                row.contentId = lowerSha;
                row.tier = rowTier;
                row.format = (sqlite3_column_int(st.stmt, 1) == 1) ? RenditionFormat::Png : RenditionFormat::Jpeg;
                row.relPath = rel;
                row.bytes = sqlite3_column_int64(st.stmt, 3);
                row.opaque = sqlite3_column_int(st.stmt, 4) != 0;
                row.avgRgb = static_cast<std::uint32_t>(sqlite3_column_int64(st.stmt, 5));

                if (rowTier <= tier) {
                    rend = std::move(row);
                    absPath = std::move(candidatePath);
                    break;
                }
                if (!bestHigher) {
                    bestHigher = std::move(row);
                    bestHigherPath = std::move(candidatePath);
                }
            }
            if (!rend && bestHigher) {
                rend = std::move(bestHigher);
                absPath = std::move(bestHigherPath);
            }
        }
    }

    if (!rend) return {};

    ProbeResult out;
    out.hit = true;
    out.path = std::move(absPath);
    out.contentId = rend->contentId;
    out.tier = rend->tier;
    out.format = rend->format;
    out.opaque = rend->opaque;
    out.avgRgb = rend->avgRgb;
    return out;
}

namespace {

// Compare evidence for the current request. A changed locator alone has no
// ordering. A known image at that locator is independent evidence.
ExtensionSelection chooseExtension(const ExtensionRequest &request, ProbeResult subject,
                                   ProbeResult ref, ProbeResult digest, int tier, bool allowLower)
{
    const auto sha = toLowerAscii(request.sha256Hex);
    const auto conflicts = [&](const ProbeResult &p) {
        return p.hit && isValidSha256Hex(sha) && request.digestPx > 0
            && p.representationPx == request.digestPx && p.contentId != sha;
    };
    if (ref.hit) ref.provisional |= request.provisional;
    const bool digestMatchesSubject = subject.hit && subject.contentId == sha;
    const bool useDigest = digest.hit
        && (!ref.hit || conflicts(ref)) && (!subject.hit || conflicts(subject) || subject.provisional);
    const auto &candidate = useDigest ? digest : ref;
    bool replace = !subject.hit;
    if (subject.hit && candidate.hit) {
        if (candidate.sourceVersion && subject.sourceVersion && candidate.sourceVersion < subject.sourceVersion) {
            replace = false;
        } else if (candidate.provisional != subject.provisional) {
            replace = !candidate.provisional;
        } else if (candidate.sourceVersion != subject.sourceVersion) {
            replace = candidate.sourceVersion > subject.sourceVersion;
        } else if (digestMatchesSubject && conflicts(candidate)) {
            replace = false;
        } else if (candidate.contentId == sha && conflicts(subject)) {
            replace = true;
        } else if (candidate.tier < tier && candidate.tier < subject.tier) {
            replace = false;
        } else {
            replace = candidate.contentId != subject.contentId
                || (!candidate.sourceRef.empty() && subject.sourceRef != candidate.sourceRef);
        }
    }
    ExtensionSelection result;
    result.fromSubject = !replace;
    result.probe = replace ? std::move(useDigest ? digest : ref) : std::move(subject);
    auto &best = result.probe;
    if (!best.hit) return result;
    const bool staleDescriptor = request.sourceVersion && best.sourceVersion > request.sourceVersion;
    result.needsValidation = !staleDescriptor && !request.provisional
        && (conflicts(best) || request.sourceVersion > best.sourceVersion
            || (best.provisional && !request.artworkRef.empty()));
    result.needsUpgrade = best.tier < tier;
    if (!allowLower && best.tier != tier) {
        result.probe = {};
        return result;
    }
    result.canBackfill = replace && !useDigest && !request.subjectUri.empty()
        && !result.needsValidation && !staleDescriptor;
    return result;
}

} // namespace

ExtensionSelection ArtworkStore::selectExtensionLocked(const ExtensionRequest &request, int tier,
                                                        bool allowLowerTierFallback) const
{
    if (!persistent_ || !db_) return {};
    const auto probe = [&](AliasKind kind, const ExtensionRequest &owner) {
        ProbeResult hit;
        if (const auto row = lookupAliasLocked(kind, owner)) {
            hit = probeContentIdLocked(row->contentId, tier, true);
            if (hit.hit) {
                hit.sourceRef = row->sourceRef;
                hit.provisional = row->provisional;
                hit.sourceVersion = row->sourceVersion;
                hit.representationPx = row->representationPx;
            }
        }
        return hit;
    };
    auto subject = probe(AliasKind::Subject, request);
    auto ref = probe(AliasKind::Ref, request);
    const bool fallback = !request.connectionId.empty() && !subject.hit && !ref.hit;
    if (fallback) {
        auto pub = request;
        pub.connectionId.clear();
        subject = probe(AliasKind::Subject, pub);
        ref = probe(AliasKind::Ref, pub);
    }
    ProbeResult digest;
    const auto sha = toLowerAscii(request.sha256Hex);
    if (isValidSha256Hex(sha) && sha != subject.contentId && sha != ref.contentId) {
        digest = probeContentIdLocked(sha, tier, true);
        digest.provisional = request.provisional;
        digest.representationPx = request.digestPx;
        digest.sourceVersion = request.sourceVersion;
    }
    auto result = chooseExtension(request, std::move(subject), std::move(ref), std::move(digest),
                                  tier, allowLowerTierFallback);
    if (fallback) result.canBackfill = false;
    return result;
}

ExtensionSelection ArtworkStore::selectExtension(const ExtensionRequest &request, int requestedPx,
                                                  bool allowNowPlaying1024, bool allowLowerTierFallback) const
{
    std::scoped_lock lock(dbMutex_);
    return selectExtensionLocked(request, ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024),
                                 allowLowerTierFallback);
}

void ArtworkStore::backfillExtension(const ExtensionRequest &request, const ExtensionSelection &selection)
{
    if (!selection.canBackfill || !selection.probe.hit) return;
    std::scoped_lock lock(dbMutex_);
    // Recheck under the write lock. A delayed hit cannot republish a removed
    // locator, cross scopes, or bind bytes from another request's digest.
    const auto current = selectExtensionLocked(request, selection.probe.tier, false);
    if (!current.canBackfill || current.probe.contentId != selection.probe.contentId) return;
    auto binding = request;
    binding.provisional = current.probe.provisional;
    binding.sourceVersion = current.probe.sourceVersion;
    putAliasLocked(AliasKind::Subject, binding, current.probe.contentId, current.probe.representationPx);
}

ProbeResult ArtworkStore::probeExtension(std::string_view extensionId,
                                         std::string_view connectionId,
                                         std::string_view artworkRef,
                                         std::string_view sha256Hex,
                                         int requestedPx,
                                         bool allowNowPlaying1024,
                                         bool allowLowerTierFallback) const
{
    return selectExtension({std::string(extensionId), std::string(connectionId), {},
                            std::string(artworkRef), std::string(sha256Hex)},
                           requestedPx, allowNowPlaying1024, allowLowerTierFallback).probe;
}

ProbeResult ArtworkStore::probeExtensionSubject(std::string_view extensionId,
                                                std::string_view connectionId,
                                                std::string_view subjectUri,
                                                int requestedPx,
                                                bool allowNowPlaying1024,
                                                bool allowLowerTierFallback) const
{
    return selectExtension({std::string(extensionId), std::string(connectionId),
                            std::string(subjectUri), {}, {}},
                           requestedPx, allowNowPlaying1024, allowLowerTierFallback).probe;
}

void ArtworkStore::recordExtensionSubjectAlias(const std::string &extensionId,
                                               const std::string &connectionId,
                                               const std::string &subjectUri,
                                               const std::string &contentId,
                                               const std::string &sourceRef,
                                               bool provisional)
{
    std::scoped_lock lock(dbMutex_);
    putAliasLocked(AliasKind::Subject, {extensionId, connectionId, subjectUri, sourceRef, {}, provisional},
                   toLowerAscii(contentId), 0);
}

ProbeResult ArtworkStore::probeByContentId(std::string_view sha256Hex,
                                           int requestedPx,
                                           bool allowNowPlaying1024,
                                           bool allowLowerTierFallback) const
{
    const std::string lowerSha = toLowerAscii(sha256Hex);
    if (!isValidSha256Hex(lowerSha)) return {};
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);

    std::scoped_lock lock(dbMutex_);
    return probeContentIdLocked(lowerSha, tier, allowLowerTierFallback);
}

std::vector<std::uint8_t> ArtworkStore::readLocalArtworkSourceBytes(
    LocalArtSourceKind kind, const std::string &sourcePath, std::uint32_t *embeddedPicture,
    std::string_view contentId)
{
    if (sourcePath.empty()) return {};
    switch (kind) {
    case LocalArtSourceKind::Sidecar:
        return readRegularFileBytes(sourcePath, kMaxEncodedFileBytes);
    case LocalArtSourceKind::Embedded:
        for (const auto &picture : embeddedPictures(sourcePath)) {
            auto bytes = picture.bytes();
            if (!contentId.empty() && sha256Hex(bytes) != contentId) continue;
            if (embeddedPicture != nullptr) *embeddedPicture = picture.index;
            return bytes;
        }
        return {};
    case LocalArtSourceKind::None:
        return {};
    }
    return {};
}

std::size_t ArtworkStore::touchRenditions(std::span<const std::pair<std::string, int>> contentAndTier,
                                          bool isExtensionDelivery)
{
    if (contentAndTier.empty()) return 0;

    static constexpr std::int64_t kTouchThrottleSeconds = 60;
    static constexpr std::size_t kMaxTouchCacheEntries = 16384;

    std::scoped_lock lock(dbMutex_);
    if (!persistent_ || db_ == nullptr) return 0;

    const std::int64_t nowSec = nowEpochSeconds();
    struct DueTouch {
        std::string_view contentId;
        int tier;
        std::string cacheKey;
    };
    std::vector<DueTouch> due;
    due.reserve(contentAndTier.size());
    std::unordered_set<std::string> batchSeen;
    batchSeen.reserve(contentAndTier.size());
    for (const auto &[contentId, tier] : contentAndTier) {
        if (contentId.empty() || tier <= 0) continue;
        std::string cacheKey;
        cacheKey.reserve(contentId.size() + 16);
        cacheKey.append(contentId);
        cacheKey.push_back(':');
        cacheKey.append(std::to_string(tier));
        cacheKey.push_back(isExtensionDelivery ? 'e' : 'l');
        if (const auto it = lastTouchSec_.find(cacheKey);
            it != lastTouchSec_.end() && (nowSec - it->second) < kTouchThrottleSeconds) {
            continue;
        }
        if (!batchSeen.insert(cacheKey).second) continue;
        due.push_back({contentId, tier, std::move(cacheKey)});
    }
    if (due.empty()) return 0;

    char *err = nullptr;
    if (sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (err) sqlite3_free(err);
        return 0;
    }

    std::size_t touched = 0;
    StmtGuard st;
    const char *sql = isExtensionDelivery
        ? "UPDATE renditions SET last_access = ?1, last_delivered_ext = MAX(last_delivered_ext, ?2) "
          "WHERE content_id = ?3 AND tier = ?4"
        : "UPDATE renditions SET last_access = ?1 WHERE content_id = ?2 AND tier = ?3";

    std::vector<std::string> touchedKeys;
    touchedKeys.reserve(due.size());
    if (sqlite3_prepare_v2(db_, sql, -1, &st.stmt, nullptr) == SQLITE_OK) {
        for (auto &item : due) {
            const std::int64_t access = nextAccessLocked();
            sqlite3_reset(st.stmt);
            sqlite3_bind_int64(st.stmt, 1, access);
            if (isExtensionDelivery) {
                sqlite3_bind_int64(st.stmt, 2, nowSec);
                sqlite3_bind_text(st.stmt, 3, item.contentId.data(), static_cast<int>(item.contentId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st.stmt, 4, item.tier);
            } else {
                sqlite3_bind_text(st.stmt, 2, item.contentId.data(), static_cast<int>(item.contentId.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st.stmt, 3, item.tier);
            }
            if (sqlite3_step(st.stmt) == SQLITE_DONE) {
                const int changes = std::max(0, sqlite3_changes(db_));
                touched += static_cast<std::size_t>(changes);
                if (changes > 0) {
                    touchedKeys.push_back(std::move(item.cacheKey));
                }
            }
        }
    }

    const bool committed = (sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, &err) == SQLITE_OK);
    if (err) sqlite3_free(err);
    if (!committed) {
        sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    if (committed) {
        if (lastTouchSec_.size() + touchedKeys.size() > kMaxTouchCacheEntries) {
            std::erase_if(lastTouchSec_, [nowSec](const auto &kv) {
                return (nowSec - kv.second) >= kTouchThrottleSeconds;
            });
            if (lastTouchSec_.size() + touchedKeys.size() > kMaxTouchCacheEntries) {
                lastTouchSec_.clear();
            }
        }
        for (auto &key : touchedKeys) {
            lastTouchSec_[std::move(key)] = nowSec;
        }
    }
    return committed ? touched : 0;
}

JobId ArtworkStore::resolveLocalAsync(std::string directory,
                                      std::string filePath,
                                      int requestedPx,
                                      bool allowNowPlaying1024,
                                      Priority priority,
                                      bool forceCheck,
                                      bool readBytes,
                                      ResolveCallback callback)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::LocalResolve;
    job.priority = priority;
    job.directory = std::move(directory);
    job.filePath = std::move(filePath);
    job.tier = tier;
    job.forceCheck = forceCheck;
    job.readBytes = readBytes;
    job.dedupKey = localJobKey(job.directory, job.filePath, tier);
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

JobId ArtworkStore::lookupExtensionAsync(std::string extensionId,
                                         std::string connectionId,
                                         std::string artworkRef,
                                         std::string sha256Hex,
                                         int requestedPx,
                                         bool allowNowPlaying1024,
                                         Priority priority,
                                         bool readBytes,
                                         ResolveCallback callback)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::ExtensionLookup;
    job.priority = priority;
    job.extensionId = std::move(extensionId);
    job.connectionId = std::move(connectionId);
    job.artworkRef = std::move(artworkRef);
    job.sha256Hex = std::move(sha256Hex);
    job.tier = tier;
    job.readBytes = readBytes;
    job.dedupKey = extensionLookupJobKey(job.extensionId, job.connectionId, job.artworkRef, job.sha256Hex, tier);
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

JobId ArtworkStore::ingestExtensionBytesAsync(std::string extensionId,
                                              std::string connectionId,
                                              std::string artworkRef,
                                              std::vector<std::uint8_t> rawBytes,
                                              std::string expectedSha256Hex,
                                              int requestedPx,
                                              bool allowNowPlaying1024,
                                              Priority priority,
                                              bool readBytes,
                                              ResolveCallback callback,
                                              std::string subjectUri,
                                              bool subjectProvisional,
                                              std::optional<std::string> subjectConnectionId)
{
    const int tier = ArtworkSizing::canonicalTier(requestedPx, allowNowPlaying1024);
    Job job;
    job.kind = JobKind::ExtensionIngest;
    job.priority = priority;
    job.rawBytes = std::move(rawBytes);
    job.sha256Hex = std::move(expectedSha256Hex);
    job.tier = tier;
    job.readBytes = readBytes;
    if (!extensionId.empty() && (!artworkRef.empty() || !subjectUri.empty())) {
        Job::ExtAliasRequest req;
        req.extensionId = std::move(extensionId);
        req.connectionId = std::move(connectionId);
        req.artworkRef = std::move(artworkRef);
        req.subjectConnectionId = subjectConnectionId.value_or(req.connectionId);
        req.subjectUri = std::move(subjectUri);
        req.subjectProvisional = subjectProvisional;
        job.extAliases.push_back(std::move(req));
    }
    // Dedup only if expectedSha256Hex is known (avoid conflating different payloads for the same ref).
    if (!job.sha256Hex.empty()) {
        job.dedupKey = extensionIngestJobKey(job.sha256Hex, tier);
    }
    if (callback) {
        job.waiters.push_back({0, readBytes, std::move(callback)});
    }
    return enqueueJob(std::move(job));
}

bool ArtworkStore::cancelJob(JobId id)
{
    if (id == 0) return false;
    ResolveCallback canceledCb;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ++it) {
            for (auto wit = it->waiters.begin(); wit != it->waiters.end(); ++wit) {
                if (wit->id == id) {
                    canceledCb = std::move(wit->callback);
                    it->waiters.erase(wit);
                    std::erase_if(it->extAliases, [id](const auto &alias) { return alias.waiterId == id; });
                    if (it->waiters.empty()) {
                        pendingJobs_.erase(it);
                    }
                    goto found;
                }
            }
        }
        return false;
    }
found:
    if (canceledCb) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        canceledCb(std::move(sup));
    }
    return true;
}

std::size_t ArtworkStore::reconcileDesiredKeys(const std::unordered_set<std::string> &desiredKeys,
                                               bool preserveCritical)
{
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ) {
            const bool isMaintenance = (it->kind == JobKind::TrimBudget
                                        || it->kind == JobKind::LegacyCleanup
                                        || it->kind == JobKind::StartupSweep);
            const bool isAnonymousIngest = (it->kind == JobKind::ExtensionIngest && it->dedupKey.empty());
            if (isMaintenance || isAnonymousIngest || (preserveCritical && it->priority == Priority::Critical)
                || desiredKeys.contains(it->dedupKey)) {
                ++it;
                continue;
            }
            for (auto &w : it->waiters) {
                if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
            }
            it = pendingJobs_.erase(it);
        }
        if (activeWorkers_ == 0 && pendingJobs_.empty()) {
            idleCv_.notify_all();
        }
    }
    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }
    return canceledCallbacks.size();
}

StoreStatus ArtworkStore::setFixedBudgetBytes(std::int64_t fixedBytes)
{
    StoreStatus snap;
    bool needsTrim = false;
    {
        std::scoped_lock lock(dbMutex_);
        fixedBudgetBytes_ = fixedBytes > 0 ? std::max(fixedBytes, config_.minFixedBudgetBytes) : 0;
        snap = buildStatusLocked();
        needsTrim = (poolBytes_ > snap.effectiveBudgetBytes);
    }
    if (needsTrim) {
        scheduleMaintenanceJob(JobKind::TrimBudget);
    }
    return snap;
}

void ArtworkStore::setLibraryMetrics(std::int64_t localAlbumCount, int gridTier)
{
    bool needsTrim = false;
    {
        std::scoped_lock lock(dbMutex_);
        localAlbumCount_ = std::max<std::int64_t>(0, localAlbumCount);
        gridTier_ = ArtworkSizing::canonicalTier(gridTier, false);
        const auto budget = computeBudgetLocked(nowEpochSeconds());
        needsTrim = (poolBytes_ > budget.effectiveBudgetBytes);
    }
    if (needsTrim) {
        scheduleMaintenanceJob(JobKind::TrimBudget);
    }
}

StoreStatus ArtworkStore::status() const
{
    std::scoped_lock lock(dbMutex_);
    return buildStatusLocked();
}

StoreStats ArtworkStore::stats() const
{
    std::scoped_lock lock(statsMutex_);
    return stats_;
}

int ArtworkStore::clear()
{
    clearEpoch_.fetch_add(1, std::memory_order_acq_rel);

    {
        std::scoped_lock lock(localValidation_->mutex);
        localValidation_->observations.clear();
        localValidation_->order.clear();
    }

    // Cancel queued resolve/ingest jobs so they don't repopulate immediately.
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        for (auto it = pendingJobs_.begin(); it != pendingJobs_.end(); ) {
            if (it->kind == JobKind::LocalResolve || it->kind == JobKind::ExtensionLookup
                || it->kind == JobKind::ExtensionIngest) {
                for (auto &w : it->waiters) {
                    if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
                }
                it = pendingJobs_.erase(it);
            } else {
                ++it;
            }
        }
    }

    int removedFiles = 0;
    {
        std::scoped_lock lock(dbMutex_);
        std::error_code ec;
        if (std::filesystem::is_directory(storeDir_, ec)) {
            for (const auto &shardEnt : std::filesystem::directory_iterator(storeDir_, ec)) {
                if (!shardEnt.is_directory(ec)) continue;
                for (const auto &fileEnt : std::filesystem::directory_iterator(shardEnt.path(), ec)) {
                    if (!fileEnt.is_regular_file(ec)) continue;
                    if (::unlink(fileEnt.path().c_str()) == 0) {
                        ++removedFiles;
                    }
                }
            }
        }
        if (persistent_ && db_ != nullptr) {
            char *err = nullptr;
            const int rc = sqlite3_exec(db_,
                         "BEGIN IMMEDIATE;"
                         "DELETE FROM renditions;"
                         "DELETE FROM source_alias;"
                         "DELETE FROM folder_probe;"
                         "DELETE FROM ext_ref_alias;"
                         "DELETE FROM ext_subject_alias;"
                         "COMMIT;",
                         nullptr, nullptr, &err);
            if (err) sqlite3_free(err);
            if (rc != SQLITE_OK) {
                sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
                reloadPoolTotalsLocked();
            } else {
                poolBytes_ = 0;
                entryCount_ = 0;
            }
        } else {
            poolBytes_ = 0;
            entryCount_ = 0;
        }
        lastTouchSec_.clear();
    }

    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }
    return removedFiles;
}

void ArtworkStore::waitForIdle()
{
    std::unique_lock lock(queueMutex_);
    idleCv_.wait(lock, [this] { return pendingJobs_.empty() && activeWorkers_ == 0; });
}

void ArtworkStore::shutdown()
{
    std::vector<ResolveCallback> canceledCallbacks;
    {
        std::scoped_lock lock(queueMutex_);
        if (stopping_ && workers_.empty()) return;
        stopping_ = true;
        abandonSweep_.store(true, std::memory_order_relaxed);
        for (Job &job : pendingJobs_) {
            for (auto &w : job.waiters) {
                if (w.callback) canceledCallbacks.push_back(std::move(w.callback));
            }
        }
        pendingJobs_.clear();
        queueCv_.notify_all();
    }

    for (auto &cb : canceledCallbacks) {
        ResolveResult sup;
        sup.status = ResolveStatus::Superseded;
        cb(std::move(sup));
    }

    for (std::thread &t : workers_) {
        if (t.joinable()) t.join();
    }
    workers_.clear();

    std::scoped_lock lock(dbMutex_);
    lastTouchSec_.clear();
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    persistent_ = false;
}

} // namespace muzaiten::artwork
