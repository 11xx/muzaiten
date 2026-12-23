#include "NativeTestSupport.h"

#include "native/Fs.h"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace nt {

namespace {

std::filesystem::path defaultTempRoot()
{
    if (const char *tmpdir = std::getenv("TMPDIR"); tmpdir != nullptr && tmpdir[0] != '\0') {
        return std::filesystem::path(tmpdir);
    }
    return std::filesystem::path("/tmp");
}

} // namespace

TempDir::TempDir(std::filesystem::path path, bool valid) noexcept
    : path_(std::move(path))
    , valid_(valid)
{
}

TempDir::TempDir(std::string_view prefix)
    : TempDir(createIn(defaultTempRoot(), prefix))
{
}

TempDir TempDir::createIn(const std::filesystem::path &parent, std::string_view prefix)
{
    if (parent.empty()) {
        return TempDir(std::filesystem::path{}, false);
    }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        return TempDir(std::filesystem::path{}, false);
    }

    std::string tmpl = (parent / (std::string(prefix) + "XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = ::mkdtemp(buf.data());
    if (created == nullptr) {
        return TempDir(std::filesystem::path{}, false);
    }
    return TempDir(std::filesystem::path(created), true);
}

TempDir::~TempDir()
{
    if (valid_ && autoRemove_ && !path_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
}

TempDir::TempDir(TempDir &&other) noexcept
    : path_(std::move(other.path_))
    , valid_(std::exchange(other.valid_, false))
    , autoRemove_(other.autoRemove_)
{
}

TempDir &TempDir::operator=(TempDir &&other) noexcept
{
    if (this != &other) {
        if (valid_ && autoRemove_ && !path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
        path_ = std::move(other.path_);
        valid_ = std::exchange(other.valid_, false);
        autoRemove_ = other.autoRemove_;
    }
    return *this;
}

std::filesystem::path TempDir::filePath(std::string_view rel) const
{
    return path_ / std::filesystem::path(rel);
}

std::string TempDir::filePathString(std::string_view rel) const
{
    return filePath(rel).string();
}

bool TempDir::mkpath(std::string_view rel) const
{
    if (!valid_) {
        return false;
    }
    std::error_code ec;
    const auto target = filePath(rel);
    std::filesystem::create_directories(target, ec);
    return !ec && std::filesystem::is_directory(target, ec);
}

bool TempDir::writeFile(std::string_view rel, std::string_view bytes) const
{
    return writeFile(rel, std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
}

bool TempDir::writeFile(std::string_view rel, std::span<const std::uint8_t> bytes) const
{
    if (!valid_) {
        return false;
    }
    const auto target = filePath(rel);
    if (target.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            return false;
        }
    }
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    return out.good();
}

std::optional<std::string> TempDir::readFile(std::string_view rel) const
{
    if (!valid_) {
        return std::nullopt;
    }
    auto res = muzaiten::native::readFileText(filePath(rel));
    if (!res.has_value()) {
        return std::nullopt;
    }
    return std::move(*res);
}

ScopedEnv::ScopedEnv(std::string name, std::string_view value)
    : ScopedEnv(std::move(name), Mode::Set, value)
{
}

ScopedEnv ScopedEnv::unset(std::string name)
{
    return ScopedEnv(std::move(name), Mode::Unset, {});
}

ScopedEnv ScopedEnv::preserve(std::string name)
{
    return ScopedEnv(std::move(name), Mode::Preserve, {});
}

ScopedEnv::ScopedEnv(std::string name, Mode mode, std::string_view value)
    : name_(std::move(name))
    , active_(true)
{
    if (const char *existing = std::getenv(name_.c_str()); existing != nullptr) {
        previous_ = std::string(existing);
    }
    if (mode == Mode::Set) {
        const std::string valStr(value);
        ::setenv(name_.c_str(), valStr.c_str(), 1);
    } else if (mode == Mode::Unset) {
        ::unsetenv(name_.c_str());
    }
}

ScopedEnv::~ScopedEnv()
{
    restore();
}

ScopedEnv::ScopedEnv(ScopedEnv &&other) noexcept
    : name_(std::move(other.name_))
    , previous_(std::move(other.previous_))
    , active_(std::exchange(other.active_, false))
{
}

ScopedEnv &ScopedEnv::operator=(ScopedEnv &&other) noexcept
{
    if (this != &other) {
        restore();
        name_ = std::move(other.name_);
        previous_ = std::move(other.previous_);
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

void ScopedEnv::restore() noexcept
{
    if (!active_) {
        return;
    }
    active_ = false;
    if (previous_.has_value()) {
        ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
        ::unsetenv(name_.c_str());
    }
}

ProcessResult runProcess(
    const ProcessSpec &spec,
    int timeoutMs,
    std::string_view stdinData)
{
    return muzaiten::native::runSync(spec, std::chrono::milliseconds(timeoutMs), stdinData);
}

ProcessResult runProcess(
    std::string executable,
    std::vector<std::string> args,
    int timeoutMs,
    std::string_view stdinData)
{
    ProcessSpec spec;
    spec.executable = std::move(executable);
    spec.args = std::move(args);
    return muzaiten::native::runSync(spec, std::chrono::milliseconds(timeoutMs), stdinData);
}

std::filesystem::path executableDir()
{
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec || self.empty()) {
        return {};
    }
    return self.parent_path();
}

} // namespace nt
