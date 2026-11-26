#include "DocumentTransform.h"

#include "TransformRecords.h"
#include "Twin.h"

#include <algorithm>

namespace muzaiten::musicdata {
namespace {

class TwinDumper final : public RecordVisitor {
public:
    TwinDumper(std::ostream &target, TransformContext &owner, std::size_t tip)
        : output(target), context(owner), skips(tip) {}

    void record(Carrier, RecordKind, const Value &, ByteView raw) override
    {
        context.checkpoint();
        if (skips != 0)
            return;
        const auto line = dumpTwinRecord(raw, &context.memory);
        requireRule(line.size() <= context.options.limits.twinLineBytes, "RESOURCE-REFUSED");
        requireRule(std::ranges::equal(raw, buildTwinRecord(line, &context.memory)), "TWIN-ROUNDTRIP");
        output.write(line.data(), static_cast<std::streamsize>(line.size()));
    }

    void finish(const Digest &) override
    {
        if (skips)
            --skips;
    }

private:
    std::ostream &output;
    TransformContext &context;
    std::size_t skips;
};

bool readLine(std::istream &input, std::pmr::string &line, const TransformContext &context)
{
    line.clear();
    for (int c; (c = input.get()) != std::char_traits<char>::eof();) {
        requireRule(line.size() < context.options.limits.twinLineBytes, "RESOURCE-REFUSED");
        line += static_cast<char>(c);
        if (c == '\n')
            return true;
    }
    requireRule(input.eof() && !input.bad(), "FRAME-IO");
    requireRule(line.empty(), "TWIN-LF");
    return false;
}

Carrier twinCarrier(const Value &header)
{
    const auto name = textMember(header, "format");
    if (name == "mzt")
        return Carrier::Mzt;
    if (name == "mhm")
        return Carrier::Mhm;
    if (name == "mlb")
        return Carrier::Mlb;
    throw CodecError("FRAME-MAGIC-HEADER");
}

}

TransformReport dumpDocumentTwin(const std::filesystem::path &input, const std::filesystem::path &destination,
    std::ostream &stream, const TransformOptions &options, std::span<const std::filesystem::path> ancestors)
try {
    TransformContext context(options);
    context.checkpoint();
    OutputStage stage(destination, context);
    TwinDumper dump(stage.output(), context, ancestors.size());
    (void)TransformInput(context).read(input, ancestors, &dump);
    stage.publish(destination.empty() ? &stream : nullptr);
    return context.result();
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
} catch (const std::system_error &) {
    throw CodecError("TRANSFORM-IO");
}

TransformReport buildDocumentTwin(const std::filesystem::path &input, const std::filesystem::path &destination,
    const TransformOptions &options, std::span<const std::filesystem::path> ancestors)
try {
    TransformContext context(options);
    requireRule(!destination.empty(), "TRANSFORM-IO");
    TransformInput source(context);
    auto &twin = source.open(input);
    std::pmr::string line(&context.memory);
    requireRule(readLine(twin, line, context), "TWIN-EMPTY");
    const auto first = buildTwinRecord(line, &context.memory);
    const auto &[kind, header] = decodeNamed(first, context);
    requireRule(kind == RecordKind::Header, "FRAME-FIRST-NOT-HEADER");
    OutputStage stage(destination, context);
    FrameWriter writer(stage.output(), twinCarrier(header));
    writer.writeRecord(first);
    while (readLine(twin, line, context)) {
        context.checkpoint();
        writer.writeRecord(buildTwinRecord(line, &context.memory));
    }
    writer.finish();
    auto &binary = stage.rewind();
    (void)readObserved(ancestors.size(), context.options.reader, [&](std::size_t i) -> std::istream & {
        return i == ancestors.size() ? binary : source.open(ancestors[i]);
    }, nullptr);
    stage.publish();
    return context.result();
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
} catch (const std::system_error &) {
    throw CodecError("TRANSFORM-IO");
}

}
