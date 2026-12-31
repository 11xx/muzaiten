#include "NativeExportPublicationFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/FilePublish.h"
#include "features/DspVersion.h"
#include "indexer/FeaturesPack.h"
#include "native/Json.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using namespace nt::ExportPublicationFixture;

namespace {

const std::string kPackRefusal = "Export needs a regular file destination and --replace to overwrite it.";

struct ExportResult {
    bool published = false;
    int code = 0;
    std::string message;
};

// Creates the smallest schema-5 store the export reads: one analysed recording.
bool createStore(const std::filesystem::path &path)
{
    auto db = muzaiten::native::SqliteDb::open(path);
    if (!db) return false;
    const std::string hash(64, 'a');
    const std::string dspVer(Dsp::kDspVersion);
    const std::vector<std::string> statements{
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)",
        "INSERT INTO meta VALUES('schema_version', '5')",
        "CREATE TABLE files(path TEXT PRIMARY KEY, status TEXT, content_group_id INTEGER, decode_hash TEXT)",
        "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, version TEXT)",
        "CREATE TABLE file_features(path TEXT PRIMARY KEY, extractor TEXT, version TEXT, "
        "tempo_bpm REAL, loudness_lufs REAL, loudness_std_db REAL, "
        "spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL, "
        "spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL, energy REAL)",
        "INSERT INTO files VALUES('/synthetic/one.flac', 'ok', 1, '" + hash + "')",
        "INSERT INTO features VALUES(1, '" + dspVer + "')",
        "INSERT INTO file_features VALUES('/synthetic/one.flac', 'muzaiten-dsp', '" + dspVer + "', "
        "120, -14, 3, 2000, 500, 0.2, 0.05, 2, 0.5)",
    };
    for (const std::string &statement : statements) {
        if (!db->exec(statement)) return false;
    }
    return true;
}

ExportResult exportPack(const std::filesystem::path &path, const std::filesystem::path &store, bool replace)
{
    std::vector<std::string> arguments{"export", path.string(), "--features", store.string(), "--json"};
    if (replace) {
        arguments.emplace_back("--replace");
    }
    try {
        FeaturesPack::run(arguments);
        return {true, 0, {}};
    } catch (const FeaturesPack::Error &error) {
        return {false, error.code(), error.what()};
    }
}

} // namespace

class FeaturesPackPublishTest final {
public:
    NT_SUITE(FeaturesPackPublishTest)
        NT_CASE(exportPublishesCompletePack)
        NT_CASE(exportRefusesExistingFile)
        NT_CASE(exportRefusesExistingSymlink)
        NT_CASE(exportRefusesDestinationAppearingBeforePublication)
        NT_CASE(exportRefusesSymlinkAppearingBeforePublication)
        NT_CASE(exportRefusesDestinationWithoutHardLinks)
        NT_CASE(exportReplaceIsExplicitAfterDestinationAppeared)
    NT_END_SUITE()

    void init()
    {
        NT_VERIFY(m_temp.isValid());
        m_store = m_temp.filePath("features.sqlite");
        std::error_code ec;
        std::filesystem::remove(m_store, ec);
        NT_VERIFY(createStore(m_store));
    }

    void exportPublishesCompletePack()
    {
        const auto directory = freshDirectory("publish");
        const auto path = directory / "scalars.ndjson";
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY2(result.published, result.message);
        const std::string bytes = contents(path);
        NT_COMPARE(std::count(bytes.begin(), bytes.end(), '\n'), std::ptrdiff_t{2});
        NT_VERIFY(bytes.find(std::string(64, 'a')) != std::string::npos);
        NT_COMPARE(permissionBits(path), referencePermissionBits(freshDirectory("reference")));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"scalars.ndjson"}));
    }

    void exportRefusesExistingFile()
    {
        const auto directory = freshDirectory("existing");
        const auto path = directory / "scalars.ndjson";
        NT_VERIFY(writeFile(path, foreignContent));
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY(!result.published);
        NT_COMPARE(result.code, 2);
        NT_COMPARE(result.message, kPackRefusal);
        NT_COMPARE(contents(path), std::string(foreignContent));
    }

    void exportRefusesExistingSymlink()
    {
        const auto directory = freshDirectory("symlink");
        const auto path = directory / "scalars.ndjson";
        const auto target = directory / "target.ndjson";
        NT_VERIFY(writeFile(target, foreignContent));
        NT_VERIFY(makeSymlink(target, path));
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY(!result.published);
        NT_COMPARE(result.code, 2);
        NT_COMPARE(result.message, kPackRefusal);
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_symlink(path, ec));
        NT_COMPARE(contents(target), std::string(foreignContent));
    }

    void exportRefusesDestinationAppearingBeforePublication()
    {
        const auto directory = freshDirectory("late-file");
        const auto path = directory / "scalars.ndjson";
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY(!result.published);
        NT_COMPARE(result.code, 2);
        NT_COMPARE(result.message, kPackRefusal);
        NT_COMPARE(contents(path), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"scalars.ndjson"}));
    }

    void exportRefusesSymlinkAppearingBeforePublication()
    {
        const auto directory = freshDirectory("late-symlink");
        const auto path = directory / "scalars.ndjson";
        const auto target = directory / "target.ndjson";
        NT_VERIFY(writeFile(target, foreignContent));
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path, target] { NT_VERIFY(makeSymlink(target, path)); });
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY(!result.published);
        NT_COMPARE(result.code, 2);
        NT_COMPARE(result.message, kPackRefusal);
        std::error_code ec;
        NT_VERIFY(std::filesystem::is_symlink(path, ec));
        NT_COMPARE(contents(target), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"scalars.ndjson", "target.ndjson"}));
    }

    void exportRefusesDestinationWithoutHardLinks()
    {
        const auto directory = freshDirectory("late-fallback");
        const auto path = directory / "scalars.ndjson";
        SeamReset reset;
        FilePublish::setLinkFunctionForTesting(linkWithoutHardLinks);
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        const ExportResult result = exportPack(path, m_store, false);
        NT_VERIFY(!result.published);
        NT_COMPARE(result.code, 2);
        NT_COMPARE(result.message, kPackRefusal);
        NT_COMPARE(contents(path), std::string(foreignContent));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"scalars.ndjson"}));
    }

    void exportReplaceIsExplicitAfterDestinationAppeared()
    {
        const auto referenceDirectory = freshDirectory("reference-export");
        const auto referencePath = referenceDirectory / "scalars.ndjson";
        NT_VERIFY(exportPack(referencePath, m_store, false).published);

        const auto directory = freshDirectory("late-replace");
        const auto path = directory / "scalars.ndjson";
        SeamReset reset;
        FilePublish::setBeforePublishHookForTesting([path] { (void)writeFile(path, foreignContent); });
        const ExportResult result = exportPack(path, m_store, true);
        NT_VERIFY2(result.published, result.message);
        NT_COMPARE(contents(path), contents(referencePath));
        NT_COMPARE(entries(directory), (std::vector<std::string>{"scalars.ndjson"}));
    }

private:
    std::filesystem::path freshDirectory(std::string_view name) const
    {
        NT_VERIFY(m_temp.mkpath(name));
        return m_temp.filePath(name);
    }

    nt::TempDir m_temp{"features-pack-publish-"};
    std::filesystem::path m_store;
};

NT_MAIN(FeaturesPackPublishTest)
