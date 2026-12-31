#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableCommands.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

bool isOpen(const std::filesystem::path &file)
{
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/proc/self/fd", error)) {
        std::error_code gone;
        if (std::filesystem::read_symlink(entry.path(), gone) == file && !gone) return true;
    }
    return false;
}

template<class T>
CoreResult<T> await(auto start)
{
    std::optional<CoreResult<T>> reply;
    const auto sent = start([&](CoreResult<T> result) { reply.emplace(std::move(result)); });
    if (!sent) return std::unexpected(sent.error());
    NT_VERIFY(nt::waitFor([&] { return reply.has_value(); }, 60000));
    return std::move(*reply);
}

}

class PairedReadDuringImportTest final {
public:
    NT_SUITE(PairedReadDuringImportTest)
        NT_CASE(writesContinueWhileAnImportFileIsRead)
    NT_END_SUITE()

    // A paired read reserves both writers. Waiting behind the import file
    // would hold back every listen and queue change until it is parsed.
    void writesContinueWhileAnImportFileIsRead()
    {
        nt::TempDir directory;
        AppPaths::Profile profile;
        profile.root = directory.pathString();
        profile.data = directory.filePathString("data");
        profile.state = directory.filePathString("state");
        profile.cache = directory.filePathString("cache");
        profile.config = directory.filePathString("config");
        for (const auto *name : {"data", "state", "cache", "config"}) NT_VERIFY(directory.mkpath(name));
        const auto path = HistoryPath::checked(profile, GenerationId::mint());
        std::optional<CoreResult<void>> ready;
        DomainCoordinator owner(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready.emplace(std::move(result)); });
        const auto close = nt::makeScopeGuard([&] {
            bool closed = false;
            owner.close([&] { closed = true; });
            (void)nt::waitFor([&] { return closed; }, 60000);
        });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->error().detail);

        for (int batch = 0; batch < 3; ++batch) {
            AdmitCatalogue recordings;
            for (int row = 0; row < 8000; ++row) {
                auto body = object();
                setMember(body, "id", stringValue(TypeId::mint("recording").format()));
                setMember(body, "title", stringValue("Synthetic " + std::to_string(row)));
                recordings.records.push_back({RecordKind::Recording, encodeRecord(body)});
            }
            const auto added = await<CoreCommandOutcome>([&](auto reply) {
                return owner.submit({}, CoreCommand{"seed-" + std::to_string(batch), std::move(recordings), {}}, std::move(reply));
            });
            NT_VERIFY2(added.has_value(), added ? "" : added.error().detail);
        }
        const auto bundle = directory.filePath("library.mlb");
        ExportPortable output{Carrier::Mlb, bundle, {}};
        output.includePersonal = output.includeUnclassified = true;
        const auto exported = await<PairedCut>([&](auto reply) { return owner.submit({}, std::move(output), std::move(reply)); });
        NT_VERIFY2(exported.has_value(), exported ? "" : exported.error().detail);

        std::optional<CoreResult<PortableImportOutcome>> imported;
        NT_VERIFY(owner.submit({}, ImportPortable{bundle, {}}, [&](CoreResult<PortableImportOutcome> result) {
            imported.emplace(std::move(result));
        }).has_value());
        NT_VERIFY(nt::waitFor([&] { return isOpen(std::filesystem::canonical(bundle)); }, 10000));
        std::optional<CoreResult<PairedCut>> read;
        NT_VERIFY(owner.readPair({}, {}, [&](CoreResult<PairedCut> result) { read.emplace(std::move(result)); }).has_value());
        const auto written = await<void>([&](auto reply) {
            return owner.submit({}, HistoryRuntimeRecord{TypeId::mint("evidence").format(), "play-event/1", "{}"}, std::move(reply));
        });
        NT_VERIFY2(written.has_value(), written ? "" : written.error().detail);
        NT_VERIFY2(isOpen(std::filesystem::canonical(bundle)), "The write waited for the whole import file");

        NT_VERIFY(nt::waitFor([&] { return imported && read; }, 60000));
        NT_VERIFY2(imported->has_value(), imported->has_value() ? "" : imported->error().detail);
        NT_VERIFY2(read->has_value(), read->has_value() ? "" : read->error().detail);
    }
};

NT_MAIN(PairedReadDuringImportTest)
