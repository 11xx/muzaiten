#include "scanner/DirectoryWalker.h"

#include "core/ScanReadWitness.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/LibraryScanner.h"
#include "scanner/TagRatingWriter.h"

#include <array>
#include <condition_variable>
#include <cerrno>
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

std::unordered_set<std::string> lowercaseExtensionSet()
{
    return LibraryScanner::supportedAudioExtensions();
}

// Lowercased suffix after the final '.', empty if none / dotfile.
std::string lowerSuffix(const char *name, std::size_t length)
{
    std::size_t dot = length;
    for (std::size_t i = length; i > 0; --i) {
        if (name[i - 1] == '.') {
            dot = i - 1;
            break;
        }
    }
    if (dot == length || dot == 0 || dot + 1 >= length) {
        return {};
    }
    std::string suffix(name + dot + 1, length - dot - 1);
    for (char &c : suffix) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return suffix;
}

// macOS keeps the attributes of "song.mp3" in "._song.mp3" on drives that
// cannot store them, such as exFAT and network shares.
bool isAppleDouble(const std::string &path, std::string_view name)
{
    if (!name.starts_with("._")) return false;
    const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    std::array<char, 4> magic{};
    const auto count = pread(fd, magic.data(), magic.size(), 0);
    close(fd);
    return count == 4 && std::string_view(magic.data(), magic.size()) == std::string_view("\0\x05\x16\x07", 4);
}

} // namespace

DirectoryWalker::DirectoryWalker(Config config)
    : m_config(std::move(config))
{
}

std::vector<DirectoryWalker::Found> DirectoryWalker::enumerate(const std::string &root) const
{
    const std::unordered_set<std::string> audioExtensions = lowercaseExtensionSet();
    const muzaiten::scanner::DirectoryExclusionMatcher exclusionMatcher(m_config.excludedDirectories);

    std::string rootPrefix = root;
    while (rootPrefix.size() > 1 && rootPrefix.back() == '/') {
        rootPrefix.pop_back();
    }

    std::deque<std::string> queue;
    std::mutex mutex;
    std::condition_variable cv;
    int pending = 0;
    bool done = false;

    {
        std::lock_guard<std::mutex> lock(mutex);
        queue.push_back(rootPrefix);
        ++pending;
    }

    const int threadCount = std::max(1, m_config.threads);
    std::vector<std::vector<Found>> perThread(static_cast<std::size_t>(threadCount));

    const auto cancelled = [this]() {
        return m_config.cancel != nullptr && m_config.cancel->load();
    };
    const auto report = [&](const std::string &path, int error) {
        if (!m_config.issue) return;
        std::lock_guard<std::mutex> lock(mutex);
        if (m_config.issue->count++ == 0) {
            m_config.issue->path = path;
            m_config.issue->error = error;
        }
    };

    const auto worker = [&](int index) {
        if (m_config.lowPriority) {
            setpriority(PRIO_PROCESS, 0, 10);
        }
        std::vector<Found> &results = perThread[static_cast<std::size_t>(index)];

        for (;;) {
            std::string dirPath;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [&]() { return done || !queue.empty(); });
                if (done && queue.empty()) {
                    return;
                }
                dirPath = std::move(queue.front());
                queue.pop_front();
            }

            if (!cancelled()) {
                const int fd = open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                DIR *dir = fd < 0 ? nullptr : fdopendir(fd);
                if (dir != nullptr) {
                    for (;;) {
                        errno = 0;
                        struct dirent *entry = readdir(dir);
                        if (entry == nullptr) {
                            if (errno != 0) report(dirPath, errno);
                            break;
                        }
                        if (cancelled()) {
                            break;
                        }
                        const char *name = entry->d_name;
                        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                            continue;
                        }

                        std::string childPath = dirPath;
                        if (childPath.back() != '/') childPath.push_back('/');
                        childPath.append(name);

                        unsigned char type = entry->d_type;
                        struct stat st;
                        const bool hasStat = type == DT_UNKNOWN;
                        if (hasStat) {
                            if (lstat(childPath.c_str(), &st) != 0) {
                                report(childPath, errno);
                                continue;
                            }
                            if (S_ISLNK(st.st_mode)) {
                                continue; // do not follow symlinks
                            }
                            type = S_ISDIR(st.st_mode) ? DT_DIR : (S_ISREG(st.st_mode) ? DT_REG : DT_LNK);
                        }

                        if (type == DT_DIR) {
                            if (!exclusionMatcher.empty()) {
                                std::string_view relPath;
                                if (rootPrefix == "/") {
                                    if (childPath.size() > 1) relPath = std::string_view(childPath).substr(1);
                                } else if (childPath.size() > rootPrefix.size() + 1) {
                                    relPath = std::string_view(childPath).substr(rootPrefix.size() + 1);
                                }
                                if (exclusionMatcher.matches(name, relPath)) {
                                    continue;
                                }
                            }
                            std::lock_guard<std::mutex> lock(mutex);
                            queue.push_back(std::move(childPath));
                            ++pending;
                            cv.notify_one();
                        } else if (type == DT_REG) {
                            if (std::string_view(name).starts_with(kTagRatingCopyPrefix)) {
                                continue;
                            }
                            const std::size_t len = std::char_traits<char>::length(name);
                            const std::string suffix = lowerSuffix(name, len);
                            if (suffix.empty() || audioExtensions.find(suffix) == audioExtensions.end()) {
                                continue;
                            }
                            if (!hasStat && lstat(childPath.c_str(), &st) != 0) {
                                report(childPath, errno);
                                continue;
                            }
                            if (!S_ISREG(st.st_mode)) {
                                report(childPath, ESTALE);
                                continue;
                            }
                            if (isAppleDouble(childPath, name)) {
                                continue;
                            }
                            results.push_back({std::move(childPath), *scanReadWitness(st)});
                        }
                        // DT_LNK and other types are skipped.
                    }
                    closedir(dir);
                } else {
                    report(dirPath, errno);
                    if (fd >= 0) close(fd);
                }
            }

            std::lock_guard<std::mutex> lock(mutex);
            if (cancelled()) {
                done = true;
                cv.notify_all();
                return;
            }
            if (--pending == 0) {
                done = true;
                cv.notify_all();
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(threadCount));
    for (int i = 0; i < threadCount; ++i) {
        threads.emplace_back(worker, i);
    }
    for (std::thread &thread : threads) {
        thread.join();
    }

    std::vector<Found> merged;
    std::size_t total = 0;
    for (const std::vector<Found> &chunk : perThread) {
        total += chunk.size();
    }
    merged.reserve(total);
    for (std::vector<Found> &chunk : perThread) {
        for (Found &found : chunk) {
            merged.push_back(std::move(found));
        }
    }
    return merged;
}
