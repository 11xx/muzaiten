#pragma once

#include <expected>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace muzaiten::native {

// Limits which files a child process can open, with Landlock. The limit holds
// for the child and everything it starts, and cannot be lifted again. It also
// keeps the child from signalling processes outside its own tree where the
// kernel supports that.
//
// This is not a complete sandbox. The network stays open, and so do sockets
// that the child can reach by path, such as the desktop session bus.
class FileAccessLimit final {
public:
    struct Paths {
        // A path that does not exist is left out.
        std::vector<std::filesystem::path> readOnly;
        std::vector<std::filesystem::path> readWrite;
    };

    // Fails when the kernel has no Landlock.
    static std::expected<std::shared_ptr<const FileAccessLimit>, std::string> create(const Paths &paths);
    // Programs, libraries, certificates and name lookup, but nothing personal.
    static std::vector<std::filesystem::path> systemPaths();
    static bool available() noexcept;

    ~FileAccessLimit();
    FileAccessLimit(const FileAccessLimit &) = delete;
    FileAccessLimit &operator=(const FileAccessLimit &) = delete;

    // Applies the limit to the calling thread. Only system calls, so a forked
    // child can use it before exec. Returns 0 or errno.
    int apply() const noexcept;

private:
    explicit FileAccessLimit(int ruleset) noexcept : m_ruleset(ruleset) {}
    int m_ruleset;
};

} // namespace muzaiten::native
