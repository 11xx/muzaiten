#include "TransformIO.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::musicdata {
namespace {

void checkCancellation(const std::function<bool()> &cancelled)
{
    requireRule(!cancelled || !cancelled(), "CANCELLED");
}

struct SharedCancellation {
    std::function<bool()> first;
    std::function<bool()> second;

    bool operator()() const
    {
        return (first && first()) || (second && second());
    }
};

// Share one live cancellation state across transform checkpoints, I/O buffers,
// and by-value reader copies so stateful predicates are never duplicated.
std::function<bool()> shareCancellation(std::function<bool()> first, std::function<bool()> second)
{
    if (!first && !second)
        return {};
    auto state = std::make_shared<SharedCancellation>(SharedCancellation{std::move(first), std::move(second)});
    return [state = std::move(state)] { return (*state)(); };
}

const char *outputRule(int code)
{
    return code == ENOSPC || code == EDQUOT || code == EFBIG ? "RESOURCE-REFUSED" : "TRANSFORM-IO";
}

[[noreturn]] void refuseOutput(int code, const std::string &remains = "Nothing was saved.")
{
    const std::string reason = code == ENOSPC || code == EDQUOT ? "There is not enough free space for this file. "
        : code == EFBIG ? "The file is too large for this drive. " : "The file could not be written. ";
    throw OutputError(outputRule(code), reason + remains);
}

void checkOutputIo(bool ok)
{
    if (!ok) refuseOutput(errno);
}

// Every byte is in place under the chosen name, so the file stays.
void checkConfirmed(bool ok, const std::filesystem::path &path)
{
    if (!ok)
        throw OutputError(outputRule(errno), "The drive did not confirm that " + path.string()
            + " is complete. Check the file before you rely on it.");
}

bool lacksHardLinks(int code)
{
    switch (code) {
    case EPERM:
    case EOPNOTSUPP:
    case EXDEV:
        return true;
    default:
        return code == ENOTSUP;
    }
}

bool syncParentDirectory(const std::filesystem::path &target)
{
    const auto parent = target.has_parent_path() ? target.parent_path() : std::filesystem::path(".");
    const int dirFd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0)
        return false;
    int rc = 0;
    do {
        rc = ::fsync(dirFd);
    } while (rc != 0 && errno == EINTR);
    const int saved = errno;
    ::close(dirFd);
    if (rc != 0 && saved != EINVAL && saved != EROFS) {
        errno = saved;
        return false;
    }
    return true;
}

bool writeAllDescriptor(int fd, const char *data, std::size_t size)
{
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) {
            errno = EIO;
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return true;
}

// Removes the file this process created, which the open descriptor identifies. Another file that
// took the name in the meantime stays. Returns whether the created file is gone.
bool removeCreated(int fd, const std::filesystem::path &path)
{
    struct stat created{}, named{};
    if (::fstat(fd, &created) != 0)
        return false;
    if (::lstat(path.c_str(), &named) != 0)
        return errno == ENOENT;
    if (named.st_dev != created.st_dev || named.st_ino != created.st_ino)
        return true;
    return ::unlink(path.c_str()) == 0;
}

}

TransformContext::TransformContext(const TransformOptions &settings)
    : options(settings), memory(settings.limits.retainedBytes)
{
    auto shared = shareCancellation(std::move(options.cancelled), std::move(options.reader.cancelled));
    options.cancelled = shared;
    options.reader.cancelled = std::move(shared);
}

void TransformContext::checkpoint() const
{
    checkCancellation(options.cancelled);
}

TransformReport TransformContext::result()
{
    report.peakRetainedBytes = memory.peakBytes();
    return report;
}

CountedInput::CountedInput(std::streambuf &input, std::uint64_t &bytes, std::uint64_t maximum,
    const std::function<bool()> &cancellation)
    : source(input), count(bytes), limit(maximum), cancelled(cancellation)
{
}

void CountedInput::restrictTo(std::uint64_t maximum)
{
    limit = std::min(limit, maximum);
    requireRule(count <= limit, "RESOURCE-REFUSED");
}

CountedInput::int_type CountedInput::underflow()
try {
    checkCancellation(cancelled);
    const auto remaining = limit - count;
    if (!remaining) {
        requireRule(traits_type::eq_int_type(source.sgetc(), traits_type::eof()), "RESOURCE-REFUSED");
        return traits_type::eof();
    }
    // Give a standalone route its label before buffering any frame bytes.
    const auto chunk = std::exchange(first, false) ? carrierLabelBytes : buffer.size();
    const auto want = static_cast<std::streamsize>(std::min<std::uint64_t>(remaining, chunk));
    const auto size = source.sgetn(buffer.data(), want);
    if (size == 0)
        return traits_type::eof();
    count += static_cast<std::uint64_t>(size);
    setg(buffer.data(), buffer.data(), buffer.data() + size);
    return traits_type::to_int_type(*gptr());
} catch (const std::ios_base::failure &) {
    checkCancellation(cancelled);
    throw CodecError("FRAME-IO");
}

std::istream &TransformInput::open(const std::filesystem::path &path)
{
    context.checkpoint();
    if (file.is_open())
        file.close();
    file.rdbuf()->pubsetbuf(nullptr, 0);
    file.open(path, std::ios::binary);
    requireRule(bool(file), "FRAME-IO");
    buffer.emplace(*file.rdbuf(), context.report.serializedBytes,
        context.options.limits.serializedBytes, context.options.cancelled);
    stream.rdbuf(&*buffer);
    stream.exceptions(std::ios::badbit);
    return stream;
}

DocumentRead TransformInput::read(const std::filesystem::path &path, std::span<const std::filesystem::path> bases,
    RecordVisitor *observer, bool bundle)
{
    return readObserved(bases.size(), context.options.reader, [&](std::size_t index) -> std::istream & {
        return open(index == bases.size() ? path : bases[index]);
    }, observer, bundle);
}

OutputStage::OutputStage(const std::filesystem::path &target, TransformContext &owner)
    : context(owner), destination(target)
{
    // On the target filesystem, link() is an atomic create-if-absent.
    const auto directory = destination.empty() ? std::filesystem::temp_directory_path()
        : destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    auto pattern = (directory / ".mdm-stage-XXXXXX").string();
    const int fd = ::mkostemp(pattern.data(), O_CLOEXEC);
    checkOutputIo(fd >= 0);
    try {
        file = ::fdopen(fd, "w+b");
        requireRule(file != nullptr, "TRANSFORM-IO");
        if (destination.empty()) {
            requireRule(::unlink(pattern.c_str()) == 0, "TRANSFORM-IO");
        } else {
            temporary = pattern;
        }
    } catch (...) {
        if (file)
            std::fclose(file);
        else
            ::close(fd);
        ::unlink(pattern.c_str());
        throw;
    }
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    staged.exceptions(std::ios::badbit);
}

OutputStage::~OutputStage()
{
    if (file)
        std::fclose(file);
    if (!temporary.empty())
        ::unlink(temporary.c_str());
}

std::streamsize OutputStage::xsputn(const char *data, std::streamsize size)
{
    context.checkpoint();
    const auto bytes = static_cast<std::uint64_t>(size);
    const auto &limits = context.options.limits;
    auto &written = context.report.stagedBytes;
    requireRule(!sealed && bytes <= limits.stageBytes - written, "RESOURCE-REFUSED");
    checkOutputIo(std::fwrite(data, 1, static_cast<std::size_t>(size), file) == bytes);
    written += bytes;
    ownStagedBytes += bytes;
    return size;
}

OutputStage::int_type OutputStage::overflow(int_type ch)
{
    if (!traits_type::eq_int_type(ch, traits_type::eof())) {
        const char byte = traits_type::to_char_type(ch);
        xsputn(&byte, 1);
    }
    return traits_type::not_eof(ch);
}

OutputStage::int_type OutputStage::underflow()
{
    context.checkpoint();
    const auto size = std::fread(buffer.data(), 1, buffer.size(), file);
    requireRule(!std::ferror(file), "TRANSFORM-IO");
    if (size == 0)
        return traits_type::eof();
    setg(buffer.data(), buffer.data(), buffer.data() + size);
    return traits_type::to_int_type(*gptr());
}

void OutputStage::seal()
{
    if (!sealed) {
        checkOutputIo(std::fflush(file) == 0);
        sealed = true;
    }
}

std::istream &OutputStage::rewind()
{
    seal();
    requireRule(std::fseek(file, 0, SEEK_SET) == 0, "TRANSFORM-IO");
    setg(nullptr, nullptr, nullptr);
    staged.clear();
    return staged;
}

OutputStage::DescriptorIdentity OutputStage::descriptorIdentity() const
{
    requireRule(file != nullptr, "TRANSFORM-IO");
    struct stat info{};
    requireRule(::fstat(::fileno(file), &info) == 0, "TRANSFORM-IO");
    requireRule(S_ISREG(info.st_mode) && info.st_uid == ::geteuid()
        && (info.st_mode & 077) == 0 && info.st_size >= 0, "TRANSFORM-IO");
    return {
        static_cast<std::uint64_t>(info.st_dev),
        static_cast<std::uint64_t>(info.st_ino),
        static_cast<std::uint64_t>(info.st_size),
    };
}

void OutputStage::publish(std::ostream *destinationStream)
{
    const auto bytes = ownStagedBytes;
    requireRule(context.report.stagedBytes <= context.options.limits.outputBytes, "RESOURCE-REFUSED");
    requireRule(bytes <= context.options.limits.outputBytes, "RESOURCE-REFUSED");
    seal();
    context.checkpoint();
    if (!destinationStream) {
        checkOutputIo(::fsync(::fileno(file)) == 0);
        const auto fdIdentity = descriptorIdentity();
        requireRule(fdIdentity.size == bytes, "STAGE-REPLACED");
        struct stat pathInfo{};
        requireRule(::lstat(temporary.c_str(), &pathInfo) == 0
            && S_ISREG(pathInfo.st_mode) && pathInfo.st_uid == ::geteuid()
            && (pathInfo.st_mode & 077) == 0 && pathInfo.st_size >= 0
            && static_cast<std::uint64_t>(pathInfo.st_dev) == fdIdentity.device
            && static_cast<std::uint64_t>(pathInfo.st_ino) == fdIdentity.inode
            && static_cast<std::uint64_t>(pathInfo.st_size) == fdIdentity.size,
            "STAGE-REPLACED");
    }
    if (destinationStream) {
        // No document or resource refusal can follow the start of stdout publication.
        rewind();
        std::array<char, 16384> chunk;
        std::uint64_t left = bytes;
        while (left != 0) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, chunk.size()));
            requireRule(std::fread(chunk.data(), 1, want, file) == want, "TRANSFORM-IO");
            destinationStream->write(chunk.data(), static_cast<std::streamsize>(want));
            requireRule(bool(*destinationStream), "TRANSFORM-IO");
            left -= want;
        }
        destinationStream->flush();
        requireRule(bool(*destinationStream), "TRANSFORM-IO");
        const auto closed = std::fclose(std::exchange(file, nullptr));
        checkOutputIo(closed == 0);
    } else {
        context.checkpoint();
        if (::link(temporary.c_str(), destination.c_str()) != 0) {
            const int linkErrno = errno;
            if (linkErrno == EEXIST) {
                std::fclose(std::exchange(file, nullptr));
                throw CodecError("OUTPUT-EXISTS");
            }
            if (!lacksHardLinks(linkErrno)) {
                std::fclose(std::exchange(file, nullptr));
                errno = linkErrno;
                checkOutputIo(false);
            }
            // Fallback for filesystems without hard links (vfat, exFAT, SMB, FUSE):
            // create the destination exclusively and stream verified staged bytes.
            const int dstFd = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (dstFd < 0) {
                const int openErrno = errno;
                std::fclose(std::exchange(file, nullptr));
                if (openErrno == EEXIST)
                    throw CodecError("OUTPUT-EXISTS");
                errno = openErrno;
                checkOutputIo(false);
            }
            bool copyOk = (std::fseek(file, 0, SEEK_SET) == 0);
            std::array<char, 16384> chunk;
            std::uint64_t left = bytes;
            while (copyOk && left != 0) {
                const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(left, chunk.size()));
                if (std::fread(chunk.data(), 1, want, file) != want) {
                    errno = EIO;
                    copyOk = false;
                    break;
                }
                if (!writeAllDescriptor(dstFd, chunk.data(), want)) {
                    copyOk = false;
                    break;
                }
                left -= want;
            }
            if (copyOk) {
                int syncRc = 0;
                do {
                    syncRc = ::fsync(dstFd);
                } while (syncRc != 0 && errno == EINTR);
                copyOk = (syncRc == 0);
            }
            int copyErrno = errno;
            // Some network mounts report a failed write only when a descriptor closes.
            // The original stays open so that the file can still be identified.
            if (const int written = copyOk ? ::dup(dstFd) : -1; copyOk && (written < 0 || ::close(written) != 0)) {
                copyErrno = errno;
                copyOk = false;
            }
            const bool removed = copyOk || removeCreated(dstFd, destination);
            const auto closed = ::close(dstFd);
            const int closeErrno = errno;
            const auto stagedClosed = std::fclose(std::exchange(file, nullptr));
            if (!copyOk)
                refuseOutput(copyErrno, removed ? "Nothing was saved."
                    : "Delete the incomplete file " + destination.string() + " before you try again.");
            if (closed != 0) errno = closeErrno;
            checkConfirmed(closed == 0 && stagedClosed == 0, destination);
        } else {
            const auto closed = std::fclose(std::exchange(file, nullptr));
            checkConfirmed(closed == 0, destination);
        }
        checkConfirmed(syncParentDirectory(destination), destination);
    }
    context.report.emittedBytes = bytes;
}

DocumentRead readMztForImport(const std::filesystem::path &input, const ReaderOptions &reader,
    const std::function<bool()> &cancelled, std::uint64_t serializedLimit)
{
    TransformOptions options;
    options.reader = reader;
    options.cancelled = cancelled;
    options.limits.serializedBytes = std::min(serializedLimit, mztRouteSerializedLimit);
    TransformContext context(options);
    auto document = TransformInput(context).read(input, {}, nullptr);
    context.checkpoint();
    requireRule(document.carrier == Carrier::Mzt, "MZT-ROUTE-CARRIER");
    return document;
}

}
