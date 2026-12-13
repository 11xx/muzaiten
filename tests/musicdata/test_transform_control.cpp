#include "musicdata/DocumentTransform.h"
#include "musicdata/PortableInput.h"
#include "musicdata/SharingProjection.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"

#include <fstream>
#include <iostream>
#include <sstream>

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
    if (argc != 3 && argc != 4)
        return 1;
    const fs::path input(argv[1]), directory(argv[2]);
    const fs::path aliasInput = argc == 4 ? fs::path(argv[3]) : input;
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
    if (!sawStage || !fs::is_empty(directory))
        return 4;

    // TransformOptions::cancelled forwards into ReaderOptions::cancelled without
    // overriding a caller-supplied ReaderOptions::cancelled callback.
    {
        ReaderOptions readerCancel;
        bool readerCalled = false;
        readerCancel.cancelled = [&] {
            readerCalled = true;
            return true;
        };
        requiresRule("CANCELLED", [&] {
            (void)readMztForImport(input, readerCancel, [] { return false; }, limit);
        });
        if (!readerCalled)
            return 9;

        // Build a compact MZT with 20 occurrences (fits in one 16 KiB read chunk)
        // so that checkpoints beyond the stream buffer reads must come from StrictRead.
        const auto multiTwin = directory / "multi.jsonl";
        const auto multiMzt = directory / "multi.mzt";
        {
            std::ofstream raw(multiMzt, std::ios::binary);
            DocumentWriter writer(raw, Carrier::Mzt);
            writer.add(RecordKind::Header, buildTwinRecord(
                "{\"header\":{\"format\":\"mzt\",\"version\":1,\"draft\":5,\"profile\":\"private\","
                "\"playlist\":\"playlist_00000000000000000000000001\","
                "\"revision\":\"revision_00000000000000000000000001\",\"kind\":\"playlist\"}}\n"));
            writer.add(RecordKind::Recording, buildTwinRecord(
                "{\"recording\":{\"id\":\"recording_00000000000000000000000001\",\"title\":\"Song\"}}\n"));
            for (int i = 1; i <= 20; ++i) {
                const auto suffix = (i < 10 ? "0" : "") + std::to_string(i);
                writer.add(RecordKind::Occurrence, buildTwinRecord(
                    "{\"occurrence\":{\"id\":\"occurrence_000000000000000000000000" + suffix +
                    "\",\"recording\":\"recording_00000000000000000000000001\","
                    "\"status\":\"resolved\",\"display\":{}}}\n"));
            }
            (void)writer.finish();
        }
        unsigned importChecks = 0;
        (void)readMztForImport(multiMzt, {}, [&] {
            ++importChecks;
            return false;
        }, fs::file_size(multiMzt));
        if (importChecks < 30)
            return 10;
        unsigned cancelAt = 0;
        requiresRule("CANCELLED", [&] {
            (void)readMztForImport(multiMzt, {}, [&] { return ++cancelAt >= 15; }, fs::file_size(multiMzt));
        });
        if (cancelAt != 15)
            return 11;

        (void)dumpDocumentTwin(multiMzt, multiTwin, std::cout);
        const auto built = directory / "built.mzt";
        unsigned buildCount = 0;
        TransformOptions buildCountOptions;
        buildCountOptions.cancelled = [&] {
            ++buildCount;
            return false;
        };
        (void)buildDocumentTwin(multiTwin, built, buildCountOptions);
        fs::remove(built);
        // More than 25 twin lines + a few I/O reads means StrictRead checked cancellation too.
        if (buildCount < 70)
            return 12;
        unsigned cancelVerify = 0;
        TransformOptions buildCancelOptions;
        buildCancelOptions.cancelled = [&] { return ++cancelVerify >= buildCount - 10; };
        requiresRule("CANCELLED", [&] { (void)buildDocumentTwin(multiTwin, built, buildCancelOptions); });
        if (fs::exists(built))
            return 13;
        fs::remove(multiTwin);
        fs::remove(multiMzt);

        TransformOptions projectReaderCancel;
        bool projectReaderHit = false;
        projectReaderCancel.cancelled = [] { return false; };
        projectReaderCancel.reader.cancelled = [&] {
            projectReaderHit = true;
            return true;
        };
        requiresRule("CANCELLED", [&] {
            (void)projectSharingDocument(input, directory / "proj-cancelled.mzt", {}, projectReaderCancel);
        });
        if (!projectReaderHit || !fs::is_empty(directory))
            return 14;

        // Stateful predicates share one live instance across transform I/O and
        // strict reader checkpoints without copying mutable state.
        const auto aliasLimit = fs::file_size(aliasInput);
        requiresRule("CANCELLED", [&] {
            (void)readMztForImport(aliasInput, {}, [n = 0]() mutable { return ++n >= 16; }, aliasLimit);
        });
        unsigned statefulCalls = 0;
        requiresRule("CANCELLED", [&] {
            (void)readMztForImport(aliasInput, {}, [n = 0, &statefulCalls]() mutable {
                ++statefulCalls;
                return ++n >= 16;
            }, aliasLimit);
        });
        if (statefulCalls != 16)
            return 15;

        // readPortableInput polls its single predicate once per checkpoint and
        // shares stateful predicate state across I/O and strict validation.
        PortableInputLimits aliasBounds;
        aliasBounds.mztBytes = aliasLimit;
        unsigned missingPolls = 0;
        Records missingRecords;
        requiresRule("FRAME-IO", [&] {
            (void)readPortableInput(directory / "absent.mzt", {}, missingRecords, [&] {
                ++missingPolls;
                return false;
            }, aliasBounds);
        });
        if (missingPolls != 1)
            return 16;

        unsigned portableCalls = 0;
        Records portableRecords;
        requiresRule("CANCELLED", [&] {
            (void)readPortableInput(aliasInput, {}, portableRecords, [n = 0, &portableCalls]() mutable {
                ++portableCalls;
                return ++n >= 16;
            }, aliasBounds);
        });
        if (portableCalls != 16)
            return 17;

        // Distinct transform and reader predicates both remain active with
        // single-poll evaluation and short-circuiting.
        {
            unsigned firstCalls = 0, secondCalls = 0;
            ReaderOptions readerOpts;
            readerOpts.cancelled = [n = 0, &secondCalls]() mutable {
                ++secondCalls;
                return ++n >= 10;
            };
            requiresRule("CANCELLED", [&] {
                (void)readMztForImport(aliasInput, readerOpts, [n = 0, &firstCalls]() mutable {
                    ++firstCalls;
                    return ++n >= 20;
                }, aliasLimit);
            });
            if (firstCalls != 10 || secondCalls != 10)
                return 18;
        }
        {
            unsigned firstCalls = 0, secondCalls = 0;
            ReaderOptions readerOpts;
            readerOpts.cancelled = [n = 0, &secondCalls]() mutable {
                ++secondCalls;
                return ++n >= 15;
            };
            requiresRule("CANCELLED", [&] {
                (void)readMztForImport(aliasInput, readerOpts, [n = 0, &firstCalls]() mutable {
                    ++firstCalls;
                    return ++n >= 8;
                }, aliasLimit);
            });
            if (firstCalls != 8 || secondCalls != 7)
                return 19;
        }
    }

    // MLB sharing projection tracks each active section's redacted sources table.
    {
        const auto addTwin = [](TransformRecords &dest, RecordKind kind, std::string_view line,
                                TransformContext &ctx) {
            dest.emplace_back(kind, buildTwinRecord(line), &ctx.memory);
        };
        const auto checkBundle = [&](SharingOptions sharing, bool expectFirstIndex, bool expectSecondIndex) {
            TransformOptions opts;
            TransformContext ctx(opts);
            auto header = decodeNamed(buildTwinRecord(
                "{\"header\":{\"format\":\"mlb\",\"version\":1,\"draft\":5,\"profile\":\"private\","
                "\"generation\":\"generation_00000000000000000000000001\","
                "\"inventory\":{\"listeners\":[],\"histories\":[],\"playlists\":["
                "\"playlist_00000000000000000000000001\",\"playlist_00000000000000000000000002\"],"
                "\"collections\":[]},"
                "\"coverage\":{\"current_state\":\"partial\",\"causal_history\":\"complete\"}}}\n"), ctx).second;
            TransformRecords records(&ctx.memory);
            addTwin(records, RecordKind::Recording,
                "{\"recording\":{\"id\":\"recording_00000000000000000000000001\",\"title\":\"Song\"}}\n", ctx);
            addTwin(records, RecordKind::Section,
                "{\"section\":{\"playlist\":\"playlist_00000000000000000000000001\","
                "\"revision\":\"revision_00000000000000000000000001\",\"kind\":\"playlist\","
                "\"sources\":[{\"locator\":\"sec1\"}]}}\n", ctx);
            addTwin(records, RecordKind::Occurrence,
                "{\"occurrence\":{\"id\":\"occurrence_00000000000000000000000001\","
                "\"recording\":\"recording_00000000000000000000000001\",\"status\":\"resolved\","
                "\"display\":{},\"source\":{\"source\":0,\"raw\":\"first\"}}}\n", ctx);
            addTwin(records, RecordKind::Section,
                "{\"section\":{\"playlist\":\"playlist_00000000000000000000000002\","
                "\"revision\":\"revision_00000000000000000000000002\",\"kind\":\"playlist\"}}\n", ctx);
            addTwin(records, RecordKind::Occurrence,
                "{\"occurrence\":{\"id\":\"occurrence_00000000000000000000000002\","
                "\"recording\":\"recording_00000000000000000000000001\",\"status\":\"resolved\","
                "\"display\":{},\"source\":{\"source\":0,\"raw\":\"second\"}}}\n", ctx);

            projectSharingRecords(Carrier::Mlb, header, records, sharing, ExportNames(&ctx.memory), ctx);
            std::vector<bool> sawSourceIndex;
            for (const auto &record : records) {
                if (record.kind == RecordKind::Occurrence) {
                    const auto [kind, body] = decodeNamed(record.bytes, ctx);
                    const auto *src = member(body, "source");
                    sawSourceIndex.push_back(member(src, "source") != nullptr);
                    if (textMember(*src, "raw").empty())
                        return false;
                }
            }
            if (sawSourceIndex != std::vector<bool>{expectFirstIndex, expectSecondIndex})
                return false;

            std::stringstream stream;
            DocumentWriter writer(stream, Carrier::Mlb);
            writer.add(RecordKind::Header, encodeNamed(RecordKind::Header, header));
            for (const auto &record : records)
                writer.add(record.kind, record.bytes);
            (void)writer.finish();
            return readDocument(stream, opts.reader).carrier == Carrier::Mlb;
        };
        if (!checkBundle(SharingOptions{.includePersonal = true, .includeUnclassified = true}, true, false))
            return 13;
        if (!checkBundle(SharingOptions{.includePersonal = false, .includeUnclassified = true}, false, false))
            return 14;
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 5;
}
