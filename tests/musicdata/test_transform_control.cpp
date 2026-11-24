#include "musicdata/DocumentTransform.h"
#include "musicdata/PortableInput.h"

#include <fstream>
#include <iostream>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

struct Records final : RecordVisitor {
    void record(Carrier, RecordKind, const Value &, ByteView) override { ++count; }
    void finish(const Digest &) override {}
    unsigned count = 0;
};

template<class Work>
void requiresRule(const char *rule, Work work)
{
    try {
        work();
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) == rule) return;
        throw;
    }
    throw std::runtime_error(std::string("Expected refusal ") + rule);
}

int main(int argc, char **argv)
try {
    static_assert(mztRouteSerializedLimit == 1073741824);
    if (argc != 3)
        return 1;
    const fs::path input(argv[1]), directory(argv[2]);
    const auto limit = fs::file_size(input);
    unsigned reads = 0;
    try {
        (void)readMztForImport(input, {}, [&] { return ++reads > 1; }, limit);
        return 2;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "CANCELLED")
            throw;
    }
    Records observed;
    PortableInputLimits bounds;
    bounds.mztBytes = limit;
    if (readPortableInput(input, {}, observed, {}, bounds).carrier != Carrier::Mzt || observed.count == 0)
        return 6;
    --bounds.mztBytes;
    requiresRule("RESOURCE-REFUSED", [&] { (void)readPortableInput(input, {}, observed, {}, bounds); });
    ++bounds.mztBytes;
    Records interrupted;
    requiresRule("CANCELLED", [&] {
        (void)readPortableInput(input, {}, interrupted, [&] { return interrupted.count != 0; }, bounds);
    });
    std::uint64_t remaining = limit;
    unsigned copyChecks = 0;
    requiresRule("CANCELLED", [&] {
        copyPortableInput(input, directory / "interrupted.mzt", remaining, [&] { return ++copyChecks > 1; });
    });
    if (remaining != limit || !fs::is_empty(directory)) return 7;

    const auto original = directory / "original.mzt";
    const auto replacement = directory / "replacement.mzt";
    fs::copy_file(input, original);
    { std::ofstream replaced(replacement); replaced << "invalid"; }
    Records pinned;
    bool renamed = false;
    const auto verified = readPortableInput(original, {}, pinned, [&] {
        if (pinned.count && !renamed) {
            fs::rename(replacement, original);
            renamed = true;
        }
        return false;
    }, bounds);
    fs::remove(original);
    if (verified.carrier != Carrier::Mzt || !renamed || pinned.count != observed.count)
        return 8;

    const auto target = directory / "cancelled.mzt";
    TransformOptions options;
    bool sawStage = false;
    options.cancelled = [&] {
        for (const auto &file : fs::directory_iterator(directory)) {
            if (file.path().filename().string().starts_with(".mdm-stage-") && file.file_size() > 0)
                sawStage = true;
        }
        return sawStage;
    };
    try {
        (void)projectSharingDocument(input, target, {}, options);
        return 3;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "CANCELLED")
            throw;
    }
    return sawStage && fs::is_empty(directory) ? 0 : 4;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 5;
}
