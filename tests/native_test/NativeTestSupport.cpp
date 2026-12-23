#include "NativeTestSupport.h"

#include "native/Crypto.h"
#include "native/Fs.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace nt {

namespace {

std::filesystem::path defaultTempRoot()
{
    if (const char *tmpdir = std::getenv("TMPDIR"); tmpdir != nullptr && tmpdir[0] != '\0') {
        return std::filesystem::path(tmpdir);
    }
    return std::filesystem::path("/tmp");
}

bool writeAllFd(int fd, std::span<const std::uint8_t> bytes) noexcept
{
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// TempDir
// ---------------------------------------------------------------------------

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
    return ::nt::writeFile(target, bytes);
}

std::optional<std::string> TempDir::readFile(std::string_view rel) const
{
    if (!valid_) {
        return std::nullopt;
    }
    return ::nt::readFile(filePath(rel));
}

// ---------------------------------------------------------------------------
// TempFile
// ---------------------------------------------------------------------------

TempFile::TempFile(std::filesystem::path path, int fd, bool valid) noexcept
    : path_(std::move(path))
    , fd_(fd)
    , valid_(valid)
{
}

TempFile::TempFile(std::string_view prefix, std::string_view suffix)
    : TempFile(createIn(defaultTempRoot(), prefix, suffix))
{
}

TempFile TempFile::createIn(
    const std::filesystem::path &parent,
    std::string_view prefix,
    std::string_view suffix)
{
    if (parent.empty()) {
        return TempFile(std::filesystem::path{}, -1, false);
    }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        return TempFile(std::filesystem::path{}, -1, false);
    }

    std::string filename;
    filename.reserve(prefix.size() + 6 + suffix.size());
    filename.append(prefix);
    filename.append("XXXXXX");
    filename.append(suffix);

    const std::string tmpl = (parent / filename).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');

    const int fd = ::mkostemps(buf.data(), static_cast<int>(suffix.size()), O_CLOEXEC);
    if (fd < 0) {
        return TempFile(std::filesystem::path{}, -1, false);
    }
    return TempFile(std::filesystem::path(buf.data()), fd, true);
}

TempFile::~TempFile()
{
    cleanup();
}

TempFile::TempFile(TempFile &&other) noexcept
    : path_(std::move(other.path_))
    , fd_(std::exchange(other.fd_, -1))
    , valid_(std::exchange(other.valid_, false))
    , autoRemove_(other.autoRemove_)
{
}

TempFile &TempFile::operator=(TempFile &&other) noexcept
{
    if (this != &other) {
        cleanup();
        path_ = std::move(other.path_);
        fd_ = std::exchange(other.fd_, -1);
        valid_ = std::exchange(other.valid_, false);
        autoRemove_ = other.autoRemove_;
    }
    return *this;
}

void TempFile::close() noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void TempFile::cleanup() noexcept
{
    close();
    if (valid_ && autoRemove_ && !path_.empty()) {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }
    valid_ = false;
}

bool TempFile::write(std::string_view bytes)
{
    return write(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
}

bool TempFile::write(std::span<const std::uint8_t> bytes)
{
    if (!valid_ || fd_ < 0) {
        return false;
    }
    return writeAllFd(fd_, bytes);
}

std::optional<std::string> TempFile::readAll() const
{
    if (!valid_ || path_.empty()) {
        return std::nullopt;
    }
    return ::nt::readFile(path_);
}

// ---------------------------------------------------------------------------
// Standalone file helpers
// ---------------------------------------------------------------------------

std::optional<std::string> readFile(const std::filesystem::path &path)
{
    auto res = muzaiten::native::readFileText(path);
    if (!res.has_value()) {
        return std::nullopt;
    }
    return std::move(*res);
}

std::optional<std::vector<std::uint8_t>> readFileBytes(const std::filesystem::path &path)
{
    auto res = muzaiten::native::readFile(path);
    if (!res.has_value()) {
        return std::nullopt;
    }
    return std::move(*res);
}

bool writeFile(const std::filesystem::path &path, std::string_view bytes)
{
    return writeFile(path, std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
}

bool writeFile(const std::filesystem::path &path, std::span<const std::uint8_t> bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    out.flush();
    return out.good();
}

bool copyFile(const std::filesystem::path &from, const std::filesystem::path &to, bool overwrite)
{
    std::error_code ec;
    const auto opts = overwrite
        ? std::filesystem::copy_options::overwrite_existing
        : std::filesystem::copy_options::none;
    return std::filesystem::copy_file(from, to, opts, ec) && !ec;
}

bool fileExists(const std::filesystem::path &path) noexcept
{
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

std::optional<std::uint64_t> fileSize(const std::filesystem::path &path) noexcept
{
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(sz);
}

// ---------------------------------------------------------------------------
// Crypto & UUID helpers
// ---------------------------------------------------------------------------

std::string randomUuid()
{
    return muzaiten::native::randomUuidV4();
}

std::string sha256Hex(std::string_view data)
{
    return muzaiten::native::sha256Hex(data);
}

std::string sha256Hex(std::span<const std::uint8_t> data)
{
    return muzaiten::native::sha256Hex(data);
}

std::string md5Hex(std::string_view data)
{
    return muzaiten::native::md5Hex(data);
}

std::string md5Hex(std::span<const std::uint8_t> data)
{
    return muzaiten::native::md5Hex(data);
}

// ---------------------------------------------------------------------------
// Executable discovery
// ---------------------------------------------------------------------------

std::optional<std::filesystem::path> findExecutable(std::string_view name)
{
    if (name.empty()) {
        return std::nullopt;
    }
    auto isExecutableFile = [](const std::filesystem::path &p) -> bool {
        struct stat st{};
        if (::stat(p.c_str(), &st) != 0) {
            return false;
        }
        return !S_ISDIR(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
    };

    if (name.find('/') != std::string_view::npos) {
        std::filesystem::path p(name);
        if (isExecutableFile(p)) {
            return p;
        }
        return std::nullopt;
    }

    const char *pathEnv = std::getenv("PATH");
    const std::string_view searchPath = (pathEnv != nullptr && pathEnv[0] != '\0')
        ? std::string_view(pathEnv)
        : std::string_view("/usr/bin:/bin");

    std::size_t start = 0;
    while (start <= searchPath.size()) {
        const std::size_t colon = searchPath.find(':', start);
        const std::string_view dir = (colon == std::string_view::npos)
            ? searchPath.substr(start)
            : searchPath.substr(start, colon - start);

        const std::filesystem::path candidate = dir.empty()
            ? (std::filesystem::path(".") / std::filesystem::path(name))
            : (std::filesystem::path(dir) / std::filesystem::path(name));
        if (isExecutableFile(candidate)) {
            return candidate;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// ScopedEnv
// ---------------------------------------------------------------------------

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

// ---------------------------------------------------------------------------
// Synchronous & asynchronous subprocess helpers
// ---------------------------------------------------------------------------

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

AsyncProcess::~AsyncProcess()
{
    alive_.invalidate();
    resetProcess();
}

void AsyncProcess::resetProcess() noexcept
{
    proc_.reset();
    pid_ = -1;
    started_ = false;
    finished_ = false;
    exitCode_ = -1;
    termSignal_ = 0;
    startError_.clear();
    stdoutBuf_.clear();
    stderrBuf_.clear();
}

bool AsyncProcess::start(const ProcessSpec &spec)
{
    resetProcess();
    alive_.reset();
    auto &loop = muzaiten::native::EventLoop::requireCurrent();

    muzaiten::native::AsyncProcess::Callbacks cbs;
    cbs.onStdout = [this, tok = alive_.token()](std::span<const std::uint8_t> chunk) {
        if (!tok.alive()) {
            return;
        }
        stdoutBuf_.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
        if (onReadyReadStdout_) {
            auto cb = onReadyReadStdout_;
            cb();
        }
    };
    cbs.onStderr = [this, tok = alive_.token()](std::span<const std::uint8_t> chunk) {
        if (!tok.alive()) {
            return;
        }
        stderrBuf_.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
        if (onReadyReadStderr_) {
            auto cb = onReadyReadStderr_;
            cb();
        }
    };
    cbs.onExit = [this, tok = alive_.token()](int code, int sig) {
        if (!tok.alive()) {
            return;
        }
        exitCode_ = code;
        termSignal_ = sig;
        finished_ = true;
        if (onFinished_) {
            auto cb = onFinished_;
            cb(code, sig);
        }
    };

    auto started = muzaiten::native::AsyncProcess::start(loop, spec, std::move(cbs));
    if (!started) {
        startError_ = std::move(started.error());
        return false;
    }
    proc_ = std::move(*started);
    pid_ = proc_->pid();
    started_ = true;
    return true;
}

bool AsyncProcess::start(
    std::string executable,
    std::vector<std::string> args,
    std::vector<std::pair<std::string, std::string>> envOverrides,
    std::filesystem::path workingDir)
{
    ProcessSpec spec;
    spec.executable = std::move(executable);
    spec.args = std::move(args);
    spec.env = std::move(envOverrides);
    spec.workingDirectory = std::move(workingDir);
    return start(spec);
}

bool AsyncProcess::write(std::string_view data)
{
    if (!proc_) {
        return false;
    }
    return proc_->writeStdin(data);
}

bool AsyncProcess::write(std::span<const std::uint8_t> data)
{
    if (!proc_) {
        return false;
    }
    return proc_->writeStdin(data);
}

void AsyncProcess::closeWriteChannel()
{
    if (proc_) {
        proc_->closeStdin();
    }
}

std::string AsyncProcess::readAllStandardOutput()
{
    return std::exchange(stdoutBuf_, {});
}

std::string AsyncProcess::readAllStandardError()
{
    return std::exchange(stderrBuf_, {});
}

bool AsyncProcess::waitForStarted(int timeoutMs)
{
    if (started_) {
        return true;
    }
    return nt::waitFor([this] { return started_; }, timeoutMs);
}

bool AsyncProcess::waitForReadyReadStdout(int timeoutMs)
{
    if (!stdoutBuf_.empty()) {
        return true;
    }
    if (!started_ || finished_) {
        return false;
    }
    (void)nt::waitFor([this] { return !stdoutBuf_.empty() || finished_; }, timeoutMs);
    return !stdoutBuf_.empty();
}

bool AsyncProcess::waitForReadyReadStderr(int timeoutMs)
{
    if (!stderrBuf_.empty()) {
        return true;
    }
    if (!started_ || finished_) {
        return false;
    }
    (void)nt::waitFor([this] { return !stderrBuf_.empty() || finished_; }, timeoutMs);
    return !stderrBuf_.empty();
}

bool AsyncProcess::waitForFinished(int timeoutMs)
{
    if (!started_) {
        return false;
    }
    if (finished_) {
        return true;
    }
    return nt::waitFor([this] { return finished_; }, timeoutMs);
}

bool AsyncProcess::sendSignal(int sig)
{
    if (!proc_) {
        return false;
    }
    return proc_->sendSignal(sig);
}

void AsyncProcess::terminate(int gracePeriodMs)
{
    if (!proc_ || !proc_->isRunning()) {
        return;
    }
    if (gracePeriodMs > 0) {
        proc_->terminate(std::chrono::milliseconds(gracePeriodMs));
    } else {
        (void)proc_->killGroup(SIGTERM);
    }
}

void AsyncProcess::kill()
{
    if (!proc_ || !proc_->isRunning()) {
        return;
    }
    (void)proc_->killGroup(SIGKILL);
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
