#include "PortableInput.h"

#include "TransformIO.h"

#include <fcntl.h>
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
    return readObserved(ancestors.size(), options.reader, [&](std::size_t index) -> std::istream & {
        context.checkpoint();
        file.open(index == ancestors.size() ? tip : ancestors[index]);
        counted.emplace(file, context.report.serializedBytes, limits.chainBytes, options.cancelled);
        stream.rdbuf(&*counted);
        stream.exceptions(std::ios::badbit);
        return stream;
    }, &bounded);
}

}
