#include "PortableInput.h"

#include "TransformIO.h"

#include <algorithm>
#include <fcntl.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::musicdata {
namespace {

class RegularInput final : public std::streambuf {
public:
    ~RegularInput() override { if (fd >= 0) ::close(fd); }

    void open(const std::filesystem::path &path)
    {
        if (fd >= 0) ::close(fd);
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        struct stat info{};
        requireRule(fd >= 0 && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0, "FRAME-IO");
        size = static_cast<std::uint64_t>(info.st_size);
        setg(nullptr, nullptr, nullptr);
    }

    std::uint64_t size = 0;

private:
    int_type underflow() override
    {
        ssize_t bytes;
        do {
            bytes = ::read(fd, data.data(), data.size());
        } while (bytes < 0 && errno == EINTR);
        requireRule(bytes >= 0, "FRAME-IO");
        if (!bytes) return traits_type::eof();
        setg(data.data(), data.data(), data.data() + bytes);
        return traits_type::to_int_type(*gptr());
    }

    int fd = -1;
    std::array<char, 16384> data;
};

class BoundedVisitor final : public RecordVisitor {
public:
    BoundedVisitor(RecordVisitor &target, const PortableInputLimits &bounds, TransformContext &owner,
        const RegularInput &source, std::optional<CountedInput> &input)
        : observer(target), limits(bounds), context(owner), file(source), counted(input) {}

    void begin(Carrier carrier) override
    {
        const auto start = context.report.serializedBytes - carrierLabelBytes;
        const auto cap = carrier == Carrier::Mzt ? std::min(limits.mztBytes, mztRouteSerializedLimit) : limits.chainBytes;
        requireRule(file.size <= limits.chainBytes - start && file.size <= cap, "RESOURCE-REFUSED");
        counted->restrictTo(start + std::min(cap, limits.chainBytes - start));
        observer.begin(carrier);
    }

    void record(Carrier carrier, RecordKind kind, const Value &body, ByteView raw) override
    {
        context.checkpoint();
        observer.record(carrier, kind, body, raw);
    }

    void finish(const Digest &digest) override
    {
        context.checkpoint();
        observer.finish(digest);
    }

    void historyMeaning(std::string_view id, const Digest &digest) override
    {
        context.checkpoint();
        observer.historyMeaning(id, digest);
    }

private:
    RecordVisitor &observer;
    const PortableInputLimits &limits;
    TransformContext &context;
    const RegularInput &file;
    std::optional<CountedInput> &counted;
};

}

DocumentRead readPortableInput(const std::filesystem::path &tip,
    std::span<const std::filesystem::path> ancestors, RecordVisitor &visitor,
    const std::function<bool()> &cancelled, const PortableInputLimits &limits)
{
    requireRule(ancestors.size() <= limits.ancestors, "RESOURCE-REFUSED");
    TransformOptions options;
    options.reader.structure.profile = ValueProfile::Muzaiten;
    options.reader.structure.decodedBudget = limits.decodedBytes;
    options.reader.retainedBudget = limits.graphBytes;
    options.reader.cancelled = cancelled;
    options.cancelled = cancelled;
    TransformContext context(options);
    RegularInput file;
    std::optional<CountedInput> counted;
    std::istream stream(nullptr);
    BoundedVisitor bounded(visitor, limits, context, file, counted);
    return readObserved(ancestors.size(), context.options.reader, [&](std::size_t index) -> std::istream & {
        context.checkpoint();
        file.open(index == ancestors.size() ? tip : ancestors[index]);
        counted.emplace(file, context.report.serializedBytes, limits.chainBytes, context.options.cancelled);
        stream.rdbuf(&*counted);
        stream.exceptions(std::ios::badbit);
        return stream;
    }, &bounded);
}

void copyPortableInput(const std::filesystem::path &source, const std::filesystem::path &destination,
    std::uint64_t &remaining, const std::function<bool()> &cancelled, std::uint64_t mztBytes)
{
    RegularInput file;
    file.open(source);
    auto limit = remaining;
    std::uint64_t copied = 0;
    CountedInput counted(file, copied, limit, cancelled);
    std::istream stream(&counted);
    stream.exceptions(std::ios::badbit);
    std::array<char, carrierLabelBytes> label{};
    requireRule(bool(stream.read(label.data(), label.size())), "FRAME-TRUNCATED");
    std::stringbuf bytes(std::string(label.data(), label.size()));
    std::istream header(&bytes);
    if (FrameReader(header).carrier() == Carrier::Mzt)
        limit = std::min({limit, mztBytes, mztRouteSerializedLimit});
    requireRule(file.size <= limit, "RESOURCE-REFUSED");
    counted.restrictTo(limit);

    const int fd = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    requireRule(fd >= 0, "TRANSFORM-IO");
    struct Output {
        int fd;
        const std::filesystem::path &destination;
        bool keep = false;
        ~Output() { if (fd >= 0) ::close(fd); if (!keep) ::unlink(destination.c_str()); }
    } output{fd, destination};
    const auto writeAll = [&](const char *data, std::size_t size) {
        while (size) {
            const auto written = ::write(fd, data, size);
            if (written < 0 && errno == EINTR) continue;
            requireRule(written > 0, "TRANSFORM-IO");
            data += written;
            size -= static_cast<std::size_t>(written);
        }
    };
    writeAll(label.data(), label.size());
    std::array<char, 65536> chunk;
    do {
        stream.read(chunk.data(), chunk.size());
        writeAll(chunk.data(), static_cast<std::size_t>(stream.gcount()));
    } while (stream);
    const auto status = ::close(std::exchange(output.fd, -1));
    requireRule(status == 0, "TRANSFORM-IO");
    requireRule(!cancelled || !cancelled(), "CANCELLED");
    remaining -= copied;
    output.keep = true;
}


}
