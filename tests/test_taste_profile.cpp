#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "core/FoldKey.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "indexer/DspVersion.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "reco/RadioFilters.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TasteProfile.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

extern char **environ;

// Stands in for link(2) of the C library, which a filesystem without hard
// links makes fail with this error. 0 links as usual.
static int linkError = 0;
extern "C" int link(const char *from, const char *to) noexcept
{
    if (linkError == 0) return ::linkat(AT_FDCWD, from, AT_FDCWD, to, 0);
    errno = linkError;
    return -1;
}

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

using muzaiten::native::Json;

std::string envStr(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

std::string readFileOrEmpty(const std::filesystem::path &path)
{
    return nt::readFile(path).value_or(std::string{});
}

std::map<std::string, std::string> snapshot(const std::filesystem::path &root)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const auto rel = std::filesystem::relative(entry.path(), root, ec);
        if (!ec) {
            files.emplace(rel.generic_string(), readFileOrEmpty(entry.path()));
        }
    }
    return files;
}

std::vector<TrackScorer::Candidate> poolFor(Database &db, const std::string &featuresPath)
{
    FeatureStore features(featuresPath);
    std::vector<TrackScorer::Candidate> pool;
    for (const auto &row : db.radioFallbackCandidates(5000)) {
        TrackScorer::Candidate candidate;
        candidate.path = row.path;
        candidate.songKey = FoldKey::songKey(row.mbRecordingId, row.artistName, row.title);
        candidate.artistFolded = FoldKey::fold(row.artistName);
        candidate.albumKey = FoldKey::albumGroupKey(row.releaseGroupId, row.albumArtistName, row.albumTitle);
        candidate.genresFolded = row.genresFolded;
        candidate.year = row.year;
        const auto scalars = features.scalarsForGroup(features.contentGroupForPath(row.path));
        if (scalars.valid) {
            candidate.tempoBpm = scalars.tempoBpm;
            candidate.energy = scalars.energy;
        }
        pool.push_back(std::move(candidate));
    }
    std::sort(pool.begin(), pool.end(), [](const auto &left, const auto &right) { return left.path < right.path; });
    return RadioFilters::excludeFlaggedCandidates(pool, db.flaggedPaths(Database::TrackFlag::NeverRadio));
}

Track libraryTrack(const std::filesystem::path &path, const std::string &genre, const std::string &date, int index)
{
    Track track;
    track.path = path.string();
    track.parentDir = path.parent_path().string();
    track.filename = path.filename().string();
    track.title = "Fixture title " + std::to_string(index);
    track.artistName = "Fixture artist " + std::to_string(index);
    track.albumArtistName = track.artistName;
    track.albumTitle = "Fixture album " + std::to_string(index);
    track.date = date;
    track.durationMs = 180000;
    track.codec = "flac";
    MetadataBlob::FullMetadata metadata;
    metadata.tags.emplace("GENRE", std::vector<std::string>{genre});
    const auto encoded = MetadataBlob::encode(metadata);
    track.fullMetadataBlob = encoded.data;
    track.fullMetadataRawSize = encoded.rawSize;
    return track;
}

bool atQuantum(double value, double quantum)
{
    return std::abs(value / quantum - std::round(value / quantum)) < 1e-9;
}

// Empty when every exported number carries at most its quantum's precision:
// shares and energy in hundredths (shares summing to exactly 1.00), tempo in
// whole BPM, and no longer decimal spelled anywhere in the file.
std::string quantizationViolation(const TasteProfile &profile, std::string_view bytes)
{
    for (const auto *shares : {&profile.genres, &profile.decades}) {
        std::int64_t hundredths = 0;
        for (const auto &[k, share] : *shares) {
            (void)k;
            if (!atQuantum(share, 0.01)) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "share %.17g", share);
                return buf;
            }
            hundredths += std::llround(share * 100.0);
        }
        if (!shares->empty() && hundredths != 100) {
            return "shares sum to " + std::to_string(hundredths) + " hundredths";
        }
    }
    for (const auto &[key, q] : profile.features) {
        const double quantum = key == "tempo_bpm" ? 1.0 : 0.01;
        for (const double value : {q.q25, q.q50, q.q75}) {
            if (!atQuantum(value, quantum)) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.17g", value);
                return key + " quartile " + buf;
            }
        }
    }
    static const std::regex kPrecise(R"(\d\.\d{3,}|[eE][-+]?\d)");
    std::cmatch match;
    if (std::regex_search(bytes.data(), bytes.data() + bytes.size(), match, kPrecise)) {
        return "spelled " + match.str();
    }
    return {};
}

std::string padInt(int value, int width)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%0*d", width, value);
    return buf;
}

std::string seedName(int index)
{
    return "seed-" + padInt(index, 2);
}

std::vector<std::string> seedNames(std::string_view listing)
{
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < listing.size()) {
        const std::size_t nl = listing.find('\n', pos);
        const std::string_view line = (nl == std::string_view::npos) ? listing.substr(pos) : listing.substr(pos, nl - pos);
        if (!line.empty()) {
            out.emplace_back(line);
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return out;
}

std::string replaceAll(std::string text, std::string_view from, std::string_view to)
{
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

// 256 buckets at share 1/256 with labels of `cjk` CJK characters (three bytes
// each) and three letters. At cjk = 76 the normalized profile is 65388 bytes,
// 148 bytes under the bound; at cjk = 77 it is over the bound.
TasteProfile nearLimitProfile(int cjk)
{
    TasteProfile profile;
    std::string cjkPrefix;
    cjkPrefix.reserve(static_cast<std::size_t>(cjk) * 3);
    for (int i = 0; i < cjk; ++i) {
        cjkPrefix.append("\xe7\x88\xb7", 3); // U+7237
    }
    for (int i = 0; i < 256; ++i) {
        std::string letters;
        letters.push_back(static_cast<char>('a' + i / 26));
        letters.push_back(static_cast<char>('a' + i % 26));
        letters.push_back('a');
        profile.genres.emplace(cjkPrefix + letters, 1.0 / 256.0);
    }
    return profile;
}

// The compact external spelling of a profile's genres, without the
// pretty-printed indentation that encode() adds.
std::string compactExchange(const TasteProfile &profile)
{
    Json genres = Json::object();
    for (const auto &[k, v] : profile.genres) {
        genres[k] = v;
    }
    return Json::object({
        {"format", "muzaiten-taste-profile"},
        {"version", 1},
        {"genres", std::move(genres)},
        {"features", Json::object()},
    }).dump();
}

// The same profile with one ASCII letter appended to the first `count` labels in
// sorted order. Shares are unchanged, and each lengthened label adds one byte to
// the canonical export.
TasteProfile lengthenedLabels(const TasteProfile &profile, int count)
{
    TasteProfile lengthened;
    int index = 0;
    for (const auto &[k, v] : profile.genres) {
        lengthened.genres.emplace(index < count ? k + "z" : k, v);
        ++index;
    }
    return lengthened;
}

// A compact spelling with an optional empty decades member, which encode() omits.
std::string emptyDecadesSpelling(const std::string &compact)
{
    return replaceAll(compact, "\"features\":{}", "\"features\":{},\"decades\":{}");
}

// A seed store with `count` entries in the indented layout, each profile in its
// normalized form.
std::string indentedSeedStore(const TasteProfile &profile, int count)
{
    std::string encoded;
    std::string error;
    if (!TasteProfiles::encode(profile, &encoded, &error)) {
        return {};
    }
    const auto normalizedOpt = muzaiten::native::parseJsonObject(encoded);
    if (!normalizedOpt) {
        return {};
    }
    Json entries = Json::array();
    for (int i = 1; i <= count; ++i) {
        entries.push_back(Json::object({
            {"name", seedName(i)},
            {"profile", *normalizedOpt},
        }));
    }
    return muzaiten::native::dumpJson(Json::object({
        {"format", "muzaiten-taste-seeds"},
        {"version", 1},
        {"profiles", std::move(entries)},
    }), 4);
}

nt::TempDir makeTempDir(std::string_view defaultPrefix, std::string_view evidencePrefix)
{
    const std::string evidence = envStr("MUZAITEN_TASTE_EVIDENCE");
    if (evidence.empty()) {
        return nt::TempDir(defaultPrefix);
    }
    std::error_code ec;
    std::filesystem::create_directories(evidence, ec);
    auto dir = nt::TempDir::createIn(evidence, evidencePrefix);
    dir.setAutoRemove(false);
    return dir;
}

} // namespace

class TasteProfileTest final {
public:
    NT_SUITE(TasteProfileTest)
        NT_CASE(supportAndScoreBounds)
        NT_CASE(quantizedAggregates)
        NT_CASE(libraryScope)
        NT_CASE(untaggedFilesAreSeparateSongs)
        NT_CASE(genreLabels)
        NT_CASE(strictParsing)
        NT_CASE(normalizedBound)
        NT_CASE(exportReplaceKeepsLink)
        NT_CASE(twoInstallations)
        NT_CASE(exportsWithoutHardLinks)
        NT_CASE(seedStoreLimits)
        NT_CASE(legacySeedStore)
        NT_CASE(constraintsAndSessionSnapshots)
    NT_END_SUITE()

    void initTestCase();
    void supportAndScoreBounds();
    void quantizedAggregates();
    void libraryScope();
    void untaggedFilesAreSeparateSongs();
    void genreLabels();
    void strictParsing();
    void normalizedBound();
    void exportReplaceKeepsLink();
    void twoInstallations();
    void exportsWithoutHardLinks();
    void seedStoreLimits();
    void legacySeedStore();
    void constraintsAndSessionSnapshots();

private:
    bool fixture(const std::filesystem::path &root, bool source);
    std::string cli(const std::filesystem::path &root, const std::vector<std::string> &arguments, int expected = 0);
    std::string m_evidence;
};

bool TasteProfileTest::fixture(const std::filesystem::path &root, bool source)
{
    std::error_code ec;
    std::filesystem::create_directories(root / "data", ec);
    if (ec) {
        return false;
    }
    Database library(std::string("taste-fixture-") + (source ? "A" : "B"));
    if (!library.open((root / "data" / "library.sqlite").string())) {
        return false;
    }
    bool ok = true;
    {
        auto db = muzaiten::native::SqliteDb::open(root / "data" / "features.sqlite");
        ok = db.has_value();
        if (ok) {
            for (const char *sql : {
                "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)",
                "INSERT INTO meta VALUES('schema_version', '1')",
                "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER)",
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness REAL, energy REAL, brightness REAL, extractor TEXT, version TEXT)"}) {
                ok = ok && db->exec(sql).has_value();
            }
        }
        auto insFile = ok ? db->prepare("INSERT INTO files VALUES(?, ?)") : std::unexpected(std::string("closed"));
        auto insFeat = ok ? db->prepare("INSERT INTO features VALUES(?, ?, -12, ?, 0.5, 'fixture', ?)") : std::unexpected(std::string("closed"));
        ok = ok && insFile.has_value() && insFeat.has_value();
        const int total = source ? 77 : 200;
        for (int i = 0; ok && i < total; ++i) {
            const bool jazz = source ? i < 61 : i % 5 == 0;
            const std::string genre = source && i == 76 ? std::string("rare genre")
                : jazz ? (source && i % 2 ? std::string("Bebop") : std::string("Jazz")) : std::string("Rock");
            const Track track = libraryTrack(
                root / "synthetic" / (padInt(i, 4) + ".flac"), genre,
                source && i == 76 ? "1971" : jazz ? "1987" : "2005", i);
            ok = library.upsertTrack(track);
            insFile->resetAndClear();
            insFile->bind(1, track.path);
            insFile->bind(2, i + 1);
            ok = ok && insFile->exec().has_value();
            insFeat->resetAndClear();
            insFeat->bind(1, i + 1);
            insFeat->bind(2, jazz ? 100.0 + i % 9 : 170.0 + i % 9);
            insFeat->bind(3, jazz ? 0.35 + i % 9 * 0.01 : 0.8 + i % 9 * 0.01);
            insFeat->bind(4, std::string_view(Dsp::kDspVersion));
            ok = ok && insFeat->exec().has_value();
        }
        std::filesystem::create_directories(root / "state", ec);
        auto stateDb = muzaiten::native::SqliteDb::open(root / "state" / "state.sqlite");
        ok = ok && stateDb.has_value()
            && stateDb->exec("CREATE TABLE fixture_state(value TEXT)").has_value()
            && stateDb->exec("INSERT INTO fixture_state VALUES('synthetic state sentinel')").has_value();
    }
    if (source) {
        ok = ok && library.setGenreAlias("Bebop", "Jazz");
    }
    return ok;
}

std::string TasteProfileTest::cli(const std::filesystem::path &root, const std::vector<std::string> &arguments, int expected)
{
    nt::ProcessSpec spec;
    spec.executable = (nt::executableDir() / ".." / "muzaiten").string();
    spec.args = arguments;
    spec.inheritEnvironment = true;
    if (environ != nullptr) {
        for (char **p = environ; *p != nullptr; ++p) {
            const std::string_view entry(*p);
            const std::size_t eq = entry.find('=');
            if (eq == std::string_view::npos) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (key.starts_with("MUZAITEN_")) {
                spec.unsetEnv.emplace_back(key);
            }
        }
    }
    spec.env = {
        {"MUZAITEN_STATE_ROOT", root.string()},
        {"QT_QPA_PLATFORM", "offscreen"},
    };
    const auto res = nt::runProcess(spec, 30000);
    if (!m_evidence.empty()) {
        std::ofstream log(std::filesystem::path(m_evidence) / "commands.jsonl", std::ios::app);
        if (log) {
            Json argArr = Json::array();
            for (const auto &a : arguments) {
                argArr.push_back(a);
            }
            log << Json::object({
                {"binary", spec.executable},
                {"arguments", std::move(argArr)},
                {"state_root", root.string()},
                {"exit", res.exitCode},
                {"stdout", res.stdoutData},
                {"stderr", res.stderrData},
            }).dump() << '\n';
        }
    }
    if (res.timedOut || res.termSignal != 0 || !res.error.empty() || res.exitCode != expected) {
        std::string joined;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i > 0) {
                joined.push_back(' ');
            }
            joined += arguments[i];
        }
        NT_FAIL("CLI failure: " + joined + "; " + res.stderrData);
    }
    return res.stdoutData;
}

void TasteProfileTest::initTestCase()
{
    const std::string evidence = envStr("MUZAITEN_TASTE_EVIDENCE");
    std::vector<std::string> toUnset;
    if (environ != nullptr) {
        for (char **p = environ; *p != nullptr; ++p) {
            const std::string_view entry(*p);
            const std::size_t eq = entry.find('=');
            if (eq == std::string_view::npos) {
                continue;
            }
            const std::string_view key = entry.substr(0, eq);
            if (key.starts_with("MUZAITEN_")) {
                toUnset.emplace_back(key);
            }
        }
    }
    for (const std::string &key : toUnset) {
        ::unsetenv(key.c_str());
    }
    if (!evidence.empty()) {
        ::setenv("MUZAITEN_TASTE_EVIDENCE", evidence.c_str(), 1);
    }
}

void TasteProfileTest::supportAndScoreBounds()
{
    std::vector<TrackScorer::Candidate> tracks;
    for (int i = 0; i < 5; ++i) {
        TrackScorer::Candidate candidate;
        candidate.path = std::to_string(i);
        candidate.genresFolded = {"jazz", "jazz"};
        candidate.tempoBpm = 100.0 + i;
        candidate.energy = i < 4 ? 0.5 : -1;
        candidate.year = i < 4 ? 1987 : 2000;
        tracks.push_back(std::move(candidate));
    }
    TasteProfile profile;
    std::string error;
    NT_VERIFY(!TasteProfiles::aggregate(tracks, false, true, &profile, &error));
    NT_VERIFY(TasteProfiles::aggregate(tracks, true, true, &profile, &error));
    NT_COMPARE(profile.genres.at("jazz"), 1.0);
    NT_VERIFY(profile.features.contains("tempo_bpm"));
    NT_VERIFY(!profile.features.contains("energy"));
    NT_VERIFY(profile.decades.empty());
    NT_COMPARE(profile.features.at("tempo_bpm").q50, 102.0);
    TrackScorer::SeedContext context;
    context.tasteProfile = &profile;
    context.tasteProfileName = "Example seed";
    for (double tempo : {-1.0, 0.0, 102.0, 300.0, std::numeric_limits<double>::infinity()}) {
        auto candidate = tracks[0];
        candidate.tempoBpm = tempo;
        const double term = TasteProfiles::similarity(profile, candidate);
        NT_VERIFY(std::isfinite(term) && term >= 0.0 && term <= TasteProfiles::MaximumScore);
        const auto scored = TrackScorer::score(candidate, {}, context);
        NT_VERIFY(ReasonText::sentence(scored.components).contains(context.tasteProfileName));
    }
    auto duplicates = tracks;
    for (auto &track : duplicates) {
        track.songKey = "one identity";
    }
    NT_VERIFY(!TasteProfiles::aggregate(duplicates, true, true, &profile, &error));
    duplicates = tracks;
    for (auto &track : duplicates) {
        track.contentGroupId = 42;
    }
    NT_VERIFY(!TasteProfiles::aggregate(duplicates, true, true, &profile, &error));
}

void TasteProfileTest::quantizedAggregates()
{
    const auto tracksWith = [](const std::vector<std::pair<std::string, int>> &genres) {
        std::vector<TrackScorer::Candidate> tracks;
        for (const auto &[genre, count] : genres) {
            for (int i = 0; i < count; ++i) {
                TrackScorer::Candidate candidate;
                candidate.path = genre + "-" + std::to_string(i);
                candidate.genresFolded = {genre};
                const auto index = static_cast<int>(tracks.size());
                candidate.tempoBpm = 96.123456789 + index % 50 * 0.731;
                candidate.energy = 0.3123456789 + index % 50 * 0.0137;
                candidate.year = 1987 + index % 3 * 10;
                tracks.push_back(std::move(candidate));
            }
        }
        return tracks;
    };
    TasteProfile profile;
    std::string bytes;
    std::string error;

    // 61/76 and 15/76 recover exactly as fractions at full precision.
    NT_VERIFY2(TasteProfiles::aggregate(tracksWith({{"jazz", 61}, {"rock", 15}}),
                                        true, true, &profile, &error), error);
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"jazz", 0.8}, {"rock", 0.2}}));
    NT_VERIFY(TasteProfiles::encode(profile, &bytes, &error));
    NT_VERIFY2(quantizationViolation(profile, bytes).empty(), quantizationViolation(profile, bytes));
    NT_COMPARE(profile.decades.size(), std::size_t{3});

    // Equal thirds: the leftover hundredth goes to the earliest label.
    NT_VERIFY(TasteProfiles::aggregate(tracksWith({{"ambient", 7}, {"blues", 7},
                                                   {"cumbia", 7}}), true, false, &profile, &error));
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"ambient", 0.34},
                                                               {"blues", 0.33},
                                                               {"cumbia", 0.33}}));
    NT_VERIFY(TasteProfiles::encode(profile, &bytes, &error));
    NT_VERIFY2(quantizationViolation(profile, bytes).empty(), quantizationViolation(profile, bytes));

    // A supported bucket below half a hundredth rounds away entirely.
    NT_VERIFY(TasteProfiles::aggregate(tracksWith({{"jazz", 1000}, {"rock", 5}}),
                                       true, false, &profile, &error));
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"jazz", 1.0}}));
    NT_VERIFY(TasteProfiles::encode(profile, &bytes, &error));
    NT_VERIFY2(quantizationViolation(profile, bytes).empty(), quantizationViolation(profile, bytes));
    NT_VERIFY(profile.features.contains("tempo_bpm"));
    NT_VERIFY(profile.features.contains("energy"));

    // The v1 parser keeps accepting finer finite values.
    NT_VERIFY(TasteProfiles::parse(R"({"format":"muzaiten-taste-profile","version":1,)"
                                   R"("genres":{"jazz":0.8026315789473685,"rock":0.19736842105263158},)"
                                   R"("features":{"energy":{"q25":0.39999999999999997,"q50":0.4,"q75":0.41}}})",
                                   &profile, &error));
}

void TasteProfileTest::libraryScope()
{
    auto temporary = makeTempDir("taste-scope-", "scope-");
    NT_VERIFY(temporary.isValid());
    const auto root = temporary.path();
    const auto libraryPath = root / "library.sqlite";
    {
        Database library("taste-scope-fixture");
        NT_VERIFY(library.open(libraryPath.string()));
        for (const auto &[directory, libraryEnabled] : {std::pair{std::string("music"), true},
                                                        std::pair{std::string("memos"), false}}) {
            NT_VERIFY(temporary.mkpath(directory));
            ScanRoot scanRoot;
            scanRoot.path = (root / directory).string();
            scanRoot.libraryEnabled = libraryEnabled;
            NT_VERIFY2(library.saveScanRoot(scanRoot), library.lastError());
        }
        int index = 0;
        const auto add = [&](const std::string &directory, const std::string &genre, int count,
                             const std::function<void(Track &)> &adjust = {}) {
            std::vector<std::string> paths;
            for (int i = 0; i < count; ++i, ++index) {
                Track track = libraryTrack(root / directory / (std::to_string(index) + ".flac"),
                                           genre, "1999", index);
                if (adjust) {
                    adjust(track);
                }
                if (!library.upsertTrack(track)) {
                    return std::vector<std::string>{};
                }
                paths.push_back(track.path);
            }
            return paths;
        };
        NT_COMPARE(add("music", "Jazz", 10).size(), std::size_t{10});
        NT_COMPARE(add("memos", "Field recording", 6).size(), std::size_t{6});
        NT_COMPARE(add("removed", "Polka", 6).size(), std::size_t{6});
        NT_COMPARE(add("music", "Noise", 6,
                       [](Track &track) { track.scanError = "no decodable audio"; }).size(), std::size_t{6});
        const std::vector<std::string> guilty = add("music", "Schlager", 6);
        const std::vector<std::string> exiled = add("music", "Rock", 5);
        NT_COMPARE(guilty.size(), std::size_t{6});
        NT_COMPARE(exiled.size(), std::size_t{5});
        for (const std::string &path : guilty) {
            NT_VERIFY(library.setTrackFlag(path, Database::TrackFlag::NoLearn, true));
        }
        for (const std::string &path : exiled) {
            NT_VERIFY(library.setTrackFlag(path, Database::TrackFlag::NeverRadio, true));
        }
    }
    const std::string before = nt::sha256Hex(readFileOrEmpty(libraryPath));
    TasteProfile profile;
    std::string error;
    NT_VERIFY2(TasteProfiles::fromLibrary(StoreFixtureFile::at(libraryPath.string()),
                                          (root / "features.sqlite").string(), true, false,
                                          &profile, &error), error);
    // Library-disabled roots, rows outside every enabled root, unplayable rows
    // and "Don't learn from this" tracks stay out; "Never play on radio" stays in.
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"jazz", 0.67}, {"rock", 0.33}}));
    std::string scopeBytes;
    NT_VERIFY(TasteProfiles::encode(profile, &scopeBytes, &error));
    NT_VERIFY(nt::writeFile(root / "scope-export.json", scopeBytes));
    NT_COMPARE(nt::sha256Hex(readFileOrEmpty(libraryPath)), before);

    const auto outdated = root / "outdated.sqlite";
    {
        auto db = muzaiten::native::SqliteDb::open(outdated);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY)").has_value());
        NT_VERIFY(db->exec("INSERT INTO schema_migrations VALUES(1)").has_value());
    }
    const std::string outdatedBefore = readFileOrEmpty(outdated);
    NT_VERIFY(!TasteProfiles::fromLibrary(StoreFixtureFile::at(outdated.string()), {}, true, false, &profile, &error));
    NT_VERIFY2(error.contains("schema"), error);
    NT_COMPARE(readFileOrEmpty(outdated), outdatedBefore);
}

void TasteProfileTest::untaggedFilesAreSeparateSongs()
{
    auto temporary = makeTempDir("taste-untagged-", "untagged-");
    NT_VERIFY(temporary.isValid());
    const auto libraryPath = temporary.path() / "library.sqlite";
    {
        Database library("taste-untagged-fixture");
        NT_VERIFY(library.open(libraryPath.string()));
        // Six folders that each hold an untagged 01.flac.
        for (int i = 0; i < 6; ++i) {
            Track track = libraryTrack(temporary.path() / std::to_string(i) / "01.flac", "Jazz", "1999", i);
            track.artistName = "[unknown artist]";
            track.albumArtistName = track.artistName;
            track.title = "01";
            track.musicBrainz = {};
            NT_VERIFY2(library.upsertTrack(track), library.lastError());
        }
    }
    TasteProfile profile;
    std::string error;
    NT_VERIFY2(TasteProfiles::fromLibrary(StoreFixtureFile::at(libraryPath.string()),
                                          temporary.filePath("features.sqlite").string(), true, false,
                                          &profile, &error), error);
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"jazz", 1.0}}));
}

void TasteProfileTest::genreLabels()
{
    // Thai lukthung carries three nonspacing marks; Devanagari sangeet carries
    // a nonspacing and a spacing combining mark; "cafe" + U+0301 is NFD.
    const std::vector<std::string> accepted{"ลูกทุ่ง", "संगीत",
                                            "rock'n'roll", "drum\xe2\x80\x99" "n\xe2\x80\x99" "bass",
                                            "children's music", "a.o.r.",
                                            "soundtrack (film)", "cafe\xcc\x81 jazz"};
    TasteProfile profile;
    for (const std::string &label : accepted) {
        profile.genres.emplace(label, 0.125);
    }
    std::string bytes;
    std::string error;
    NT_VERIFY2(TasteProfiles::encode(profile, &bytes, &error), error);
    TasteProfile parsed;
    NT_VERIFY2(TasteProfiles::parse(bytes, &parsed, &error), error);
    NT_VERIFY(parsed.genres == profile.genres);
    for (const std::string &label : {std::string("rock/pop"), std::string("https://example.test"),
                                     std::string("jazz\x07"), std::string("<b>jazz</b>"),
                                     std::string("Jazz"), std::string("unknown")}) {
        TasteProfile single;
        single.genres.emplace(label, 1.0);
        NT_VERIFY2(!TasteProfiles::encode(single, &bytes, &error), label);
    }

    // Export keeps a supported label in any of these scripts.
    std::vector<TrackScorer::Candidate> tracks;
    for (int i = 0; i < 5; ++i) {
        TrackScorer::Candidate candidate;
        candidate.path = std::to_string(i);
        candidate.genresFolded = {accepted.front()};
        tracks.push_back(std::move(candidate));
    }
    NT_VERIFY(TasteProfiles::aggregate(tracks, true, false, &profile, &error));
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{accepted.front(), 1.0}}));

    // Aliases merge labels; a canonical label outside the rules drops alone.
    TasteProfile source;
    source.genres = {{"bebop", 0.3}, {"hard bop", 0.3},
                     {"noise", 0.4}};
    source.features.emplace("energy", TasteProfile::Quantiles{0.3, 0.4, 0.5});
    const std::unordered_map<std::string, std::string> aliases{{"bebop", "jazz"},
                                                               {"hard bop", "jazz"},
                                                               {"noise", "noise/drone"}};
    const TasteProfile canonical = TasteProfiles::withAliases(source, aliases);
    NT_COMPARE(canonical.genres.size(), std::size_t{1});
    NT_VERIFY(canonical.genres.contains("jazz"));
    NT_VERIFY(std::abs(canonical.genres.at("jazz") - 1.0) < 1e-12);
    NT_COMPARE(canonical.features.at("energy").q50, 0.4);
    NT_VERIFY2(TasteProfiles::encode(canonical, &bytes, &error), error);
    source.genres.erase("noise");
    source.genres.emplace("swing", 0.4);
    NT_VERIFY(TasteProfiles::withAliases(source, aliases).genres
              == (std::map<std::string, double>{{"jazz", 0.6}, {"swing", 0.4}}));
    // 0.33 + 0.56 + 0.11 is slightly more than 1 in floating point.
    source.genres = {{"bebop", 0.33}, {"hard bop", 0.56}, {"jazz", 0.11}};
    NT_VERIFY(source.genres.at("bebop") + source.genres.at("hard bop") + source.genres.at("jazz") > 1.0);
    NT_VERIFY2(TasteProfiles::encode(TasteProfiles::withAliases(source, aliases), &bytes, &error), error);
    source.genres = {{"noise", 1.0}};
    const TasteProfile featureOnly = TasteProfiles::withAliases(source, aliases);
    NT_VERIFY(featureOnly.genres.empty());
    NT_VERIFY2(TasteProfiles::encode(featureOnly, &bytes, &error), error);
    source.features.clear();
    NT_VERIFY(!TasteProfiles::encode(TasteProfiles::withAliases(source, aliases), &bytes, &error));
}

void TasteProfileTest::strictParsing()
{
    TasteProfile profile;
    std::string error;
    const std::string good = R"({"format":"muzaiten-taste-profile","version":1,"genres":{"jazz":1},"features":{}})";
    NT_VERIFY(TasteProfiles::parse(good, &profile, &error));
    std::string encoded;
    NT_VERIFY(TasteProfiles::encode(profile, &encoded, &error));
    NT_VERIFY(TasteProfiles::parse(encoded, &profile, &error));
    const std::vector<std::string> invalid{
        std::string("{"), good.substr(0, good.size() - 1), good + "x", std::string(65537, ' '),
        replaceAll(good, "\"version\":1", "\"version\":2"),
        replaceAll(good, "\"version\":1", "\"version\":\"1\""),
        replaceAll(good, "\"features\":{}", "\"features\":{},\"artist\":\"private\""),
        replaceAll(good, "\"jazz\":1", "\"jazz\":NaN"),
        replaceAll(good, "\"jazz\":1", "\"jazz\":1e999"),
        replaceAll(good, "\"jazz\":1", "\"jazz\":-1"),
        replaceAll(good, "\"jazz\":1", "\"jazz\":0.3"),
        replaceAll(good, "\"jazz\":1", "\"jazz\":1,\"j\\u0061zz\":1"),
        replaceAll(good, "\"jazz\":1", "\"https://example.test\":1"),
        replaceAll(good, "\"features\":{}", "\"features\":{\"energy\":{\"q25\":1,\"q50\":0,\"q75\":0}}"),
        replaceAll(good, "\"features\":{}", "\"features\":{\"energy\":{\"q25\":0,\"q50\":0.5,\"q75\":2}}"),
        replaceAll(good, "\"features\":{}", "\"features\":{\"energy\":{\"q25\":0,\"q50\":null,\"q75\":1}}"),
        replaceAll(good, "\"features\":{}", "\"features\":{\"energy\":{\"q25\":0,\"q50\":0.5,\"q75\":1,\"count\":8}}"),
        replaceAll(good, "\"jazz\":1", "\"jazz\":1,\"count\":1"),
        replaceAll(good, "\"features\":{}", "\"features\":{},\"decades\":{\"1987\":1}")};
    for (const std::string &bytes : invalid) {
        const auto before = profile.genres;
        NT_VERIFY2(!TasteProfiles::parse(bytes, &profile, &error), bytes);
        NT_VERIFY(profile.genres == before);
    }
    profile.features.insert_or_assign("energy", TasteProfile::Quantiles{0, std::numeric_limits<double>::quiet_NaN(), 1});
    NT_VERIFY(!TasteProfiles::encode(profile, &encoded, &error));
}

void TasteProfileTest::normalizedBound()
{
    // 140 labels lengthened by one letter each take the 65388-byte export to 65528 bytes.
    const TasteProfile base = nearLimitProfile(76);
    std::string encoded;
    std::string error;
    NT_VERIFY2(TasteProfiles::encode(base, &encoded, &error), error);
    NT_COMPARE(encoded.size(), std::size_t{65388});
    const TasteProfile lengthened = lengthenedLabels(base, 140);
    NT_VERIFY2(TasteProfiles::encode(lengthened, &encoded, &error), error);
    NT_COMPARE(encoded.size(), std::size_t{65528});

    // Spellings that differ only by an empty decades member parse and encode identically.
    const std::string compact = compactExchange(lengthened);
    TasteProfile plain;
    TasteProfile spelled;
    NT_VERIFY2(TasteProfiles::parse(compact, &plain, &error), error);
    const std::string emptyDec = emptyDecadesSpelling(compact);
    NT_VERIFY2(TasteProfiles::parse(emptyDec, &spelled, &error), error);
    NT_VERIFY(spelled.decades.empty());
    NT_VERIFY(spelled.genres == plain.genres);
    std::string fromPlain;
    std::string fromSpelled;
    NT_VERIFY2(TasteProfiles::encode(plain, &fromPlain, &error), error);
    NT_VERIFY2(TasteProfiles::encode(spelled, &fromSpelled, &error), error);
    NT_COMPARE(fromSpelled, fromPlain);
    NT_COMPARE(fromPlain, encoded);

    // The bound is inclusive: 148 lengthened labels reach exactly 65536 bytes and
    // 149 exceed it. The compact spellings stay under the received-byte bound, so
    // the normalized check decides the 149-label refusal.
    const TasteProfile atBound = lengthenedLabels(base, 148);
    NT_VERIFY2(TasteProfiles::encode(atBound, &encoded, &error), error);
    NT_COMPARE(encoded.size(), static_cast<std::size_t>(TasteProfiles::MaximumBytes));
    const std::string atBoundDec = emptyDecadesSpelling(compactExchange(atBound));
    NT_VERIFY2(TasteProfiles::parse(atBoundDec, &spelled, &error), error);
    const TasteProfile overBound = lengthenedLabels(base, 149);
    NT_VERIFY(!TasteProfiles::encode(overBound, &encoded, &error));
    const std::string overCompact = compactExchange(overBound);
    NT_VERIFY(static_cast<std::int64_t>(overCompact.size()) < TasteProfiles::MaximumBytes);
    for (const std::string &bytes : {overCompact, emptyDecadesSpelling(overCompact)}) {
        NT_VERIFY(!TasteProfiles::parse(bytes, &spelled, &error));
        NT_VERIFY2(error.contains("Normalized"), error);
    }
}

void TasteProfileTest::exportReplaceKeepsLink()
{
    nt::TempDir temporary;
    NT_VERIFY(temporary.isValid());
    TasteProfile profile;
    profile.genres = {{"jazz", 1.0}};
    std::string preview;
    std::string error;
    NT_VERIFY(TasteProfiles::encode(profile, &preview, &error));
    const auto target = temporary.filePath("target.json");
    const auto path = temporary.filePath("taste.json");
    const auto dangling = temporary.filePath("dangling.json");
    NT_VERIFY(nt::writeFile(target, "linked file"));
    std::error_code ec;
    std::filesystem::create_symlink(target, path, ec);
    NT_VERIFY(!ec);
    std::filesystem::create_symlink(temporary.filePath("missing.json"), dangling, ec);
    NT_VERIFY(!ec);
    for (const auto &link : {path, dangling}) {
        NT_VERIFY(!TasteProfiles::write(link.string(), preview, true, &error));
        NT_COMPARE(error, std::string("Export needs a regular file destination. Links are not replaced."));
        NT_VERIFY(std::filesystem::is_symlink(link, ec));
    }
    NT_COMPARE(readFileOrEmpty(target), std::string("linked file"));
    NT_VERIFY(!nt::fileExists(temporary.filePath("missing.json")));

    NT_VERIFY(TasteProfiles::write(target.string(), preview, true, &error));
    NT_COMPARE(readFileOrEmpty(target), preview);
}

void TasteProfileTest::twoInstallations()
{
    auto temporary = makeTempDir("taste-", "fixture-");
    NT_VERIFY(temporary.isValid());
    const std::string evidence = envStr("MUZAITEN_TASTE_EVIDENCE");
    m_evidence = evidence.empty() ? std::string{} : temporary.pathString();
    const auto a = temporary.filePath("A");
    const auto b = temporary.filePath("B");
    NT_VERIFY(fixture(a, true));
    NT_VERIFY(fixture(b, false));
    const auto exported = temporary.filePath("taste.json");
    const auto aBefore = snapshot(a);
    (void)cli(a, {"radio-taste", "export", exported.string()}, 1);
    NT_VERIFY(!nt::fileExists(exported));
    const std::string preview = cli(a, {"radio-taste", "export", exported.string(), "--opt-in", "--decades", "--dry-run"});
    NT_VERIFY(!nt::fileExists(exported));
    NT_COMPARE(cli(a, {"radio-taste", "export", exported.string(), "--opt-in", "--decades"}), preview);
    NT_COMPARE(readFileOrEmpty(exported), preview);
    const auto aAfter = snapshot(a);
    NT_COMPARE(aAfter.at("data/library.sqlite"), aBefore.at("data/library.sqlite"));
    NT_COMPARE(aAfter.at("data/features.sqlite"), aBefore.at("data/features.sqlite"));
    (void)cli(a, {"radio-taste", "export", exported.string()}, 1);
    NT_COMPARE(readFileOrEmpty(exported), preview);
    (void)cli(a, {"radio-taste", "export", exported.string(), "--opt-in", "--decades"}, 1);
    NT_COMPARE(readFileOrEmpty(exported), preview);
    NT_VERIFY(nt::writeFile(temporary.filePath("preview.json"), preview));
    TasteProfile profile;
    std::string error;
    NT_VERIFY(TasteProfiles::read(exported.string(), &profile, &error));
    NT_VERIFY(profile.genres == (std::map<std::string, double>{{"jazz", 0.8}, {"rock", 0.2}}));
    NT_VERIFY2(quantizationViolation(profile, preview).empty(), quantizationViolation(profile, preview));
    NT_VERIFY(!profile.genres.contains("rare genre"));
    NT_VERIFY(!profile.decades.contains("1970"));
    for (const std::string &token : {std::string("artist"), std::string("album"), std::string("track"), std::string("mbid"),
                                     std::string("path"), std::string("time"), std::string("count"), std::string("skip"),
                                     std::string("rating"), std::string("Fixture"), a.string(), b.string()}) {
        NT_VERIFY2(preview.find(token) == std::string::npos, token);
    }
    const auto bBefore = snapshot(b);
    (void)cli(b, {"radio-taste", "import", exported.string(), "--name", "Source taste", "--dry-run"});
    NT_VERIFY(snapshot(b) == bBefore);
    (void)cli(b, {"radio-taste", "import", exported.string(), "--name", "Source taste"});
    const auto bImported = snapshot(b);
    Json hashes = Json::object();
    for (const auto &[k, v] : bImported) {
        hashes[k] = nt::sha256Hex(v);
        const auto baselinePath = temporary.filePath("B-before-rejections") / k;
        std::error_code ec;
        std::filesystem::create_directories(baselinePath.parent_path(), ec);
        NT_VERIFY(!ec);
        NT_VERIFY(nt::writeFile(baselinePath, v));
    }
    NT_VERIFY(nt::writeFile(temporary.filePath("B-unchanged-on-failure-sha256.json"), muzaiten::native::dumpJson(hashes, 4)));
    (void)cli(b, {"radio-taste", "import", exported.string(), "--name", "Source taste"}, 1);
    NT_VERIFY(snapshot(b) == bImported);
    int badIndex = 0;
    for (const std::string &bytes : {
        replaceAll(preview, "\"version\": 1", "\"version\": 2"),
        replaceAll(preview, "\"genres\":", "\"artist\": 1, \"genres\":"),
        replaceAll(preview, "\"q50\": 0.4", "\"q50\": NaN"),
        replaceAll(preview, "\"q50\": 0.4", "\"q50\": 1e999"),
        replaceAll(preview, "\"genres\":", "\"count\": 77, \"genres\":"),
        replaceAll(preview, "\"genres\":", "\"decode_hash\": \"recording\", \"genres\":"),
        replaceAll(preview, "\"version\": 1", "\"version\": 1, \"vers\\u0069on\": 1"),
        replaceAll(preview, "\"jazz\": 0.8", "\"jazz\": 0.7"),
        replaceAll(preview, "jazz", std::string(1, static_cast<char>(0xff))),
        preview.substr(0, preview.size() - 4), std::string(65537, ' ')}) {
        NT_VERIFY(bytes != preview);
        const auto bad = temporary.filePath("bad-" + std::to_string(++badIndex) + ".json");
        NT_VERIFY(nt::writeFile(bad, bytes));
        (void)cli(b, {"radio-taste", "import", bad.string(), "--name", "Source taste", "--replace"}, 1);
        NT_VERIFY(snapshot(b) == bImported);
    }
    nt::ScopedEnv bEnv("MUZAITEN_STATE_ROOT", b.string());
    std::map<std::string, TasteProfile> seeds;
    NT_VERIFY(TasteProfiles::load(&seeds, &error));
    NT_VERIFY(seeds.contains("Source taste"));
    Database db("taste-B-consumer");
    NT_VERIFY(db.open((b / "data" / "library.sqlite").string()));
    const auto pool = poolFor(db, (b / "data" / "features.sqlite").string());
    NT_COMPARE(pool.size(), std::size_t{200});
    std::mt19937_64 baselineRng(1702);
    std::mt19937_64 seededRng(1702);
    std::mt19937_64 absentRng(1702);
    RadioSession baseline(pool, {}, {{"jazz", 1.6}, {"rock", 0.3}}, 30, 100000, &baselineRng);
    RadioSession seeded(pool, {}, {{"jazz", 1.6}, {"rock", 0.3}}, 30, 100000, &seededRng);
    seeded.setTasteProfile("Source taste", seeds.at("Source taste"));
    RadioSession absent(pool, {}, {{"jazz", 1.6}, {"rock", 0.3}}, 30, 100000, &absentRng);
    TasteProfile absentProfile;
    absentProfile.genres.emplace("cumbia", 1.0);
    absent.setTasteProfile("Absent genre", absentProfile);
    int baselineJazz = 0;
    int seededJazz = 0;
    Json baselinePicks = Json::array();
    Json seededPicks = Json::array();
    Json absentPicks = Json::array();
    for (int i = 0; i < 40; ++i) {
        const auto resolve = [&db](const std::string &path) { return db.trackForPath(path); };
        const auto baselinePick = baseline.nextTracks(1, {}, resolve);
        const auto seededPick = seeded.nextTracks(1, {}, resolve);
        const auto absentPick = absent.nextTracks(1, {}, resolve);
        NT_COMPARE(baselinePick.size(), std::size_t{1});
        NT_COMPARE(seededPick.size(), std::size_t{1});
        NT_COMPARE(absentPick.size(), std::size_t{1});
        NT_COMPARE(absentPick[0].path, baselinePick[0].path);
        const std::string baselineGenre = db.radioCandidatesForPaths({baselinePick[0].path})[0].genresFolded[0];
        const std::string seededGenre = db.radioCandidatesForPaths({seededPick[0].path})[0].genresFolded[0];
        baselineJazz += baselineGenre == "jazz" ? 1 : 0;
        seededJazz += seededGenre == "jazz" ? 1 : 0;
        NT_VERIFY(seeded.reasonFor(seededPick[0].path).contains("Source taste"));
        NT_VERIFY(ReasonText::sentence(seeded.reasonComponentsFor(seededPick[0].path)).contains("Source taste"));
        Json components = Json::array();
        bool tasteComponent = false;
        for (const auto &component : seeded.reasonComponentsFor(seededPick[0].path)) {
            components.push_back(Json{{"name", component.name}, {"value", component.value}});
            if (component.name == "taste seed: Source taste") {
                tasteComponent = true;
                NT_VERIFY(component.value >= 0.0 && component.value <= TasteProfiles::MaximumScore);
            }
        }
        NT_VERIFY(tasteComponent);
        for (const auto &component : absent.reasonComponentsFor(absentPick[0].path)) {
            if (component.name == "taste seed: Absent genre") {
                NT_COMPARE(component.value, 0.0);
            }
        }
        baselinePicks.push_back(Json{{"path", baselinePick[0].path}, {"genre", baselineGenre}});
        seededPicks.push_back(Json{
            {"path", seededPick[0].path},
            {"genre", seededGenre},
            {"reason", seeded.reasonFor(seededPick[0].path)},
            {"components", std::move(components)},
        });
        absentPicks.push_back(Json{{"path", absentPick[0].path}, {"genre", baselineGenre}});
        baseline.notePlayed(baselinePick[0]);
        seeded.notePlayed(seededPick[0]);
        absent.notePlayed(absentPick[0]);
    }
    std::fprintf(stderr, "Fixed seed 1702, 40 picks: baseline jazz %d, taste-seeded jazz %d\n", baselineJazz, seededJazz);
    NT_VERIFY(seededJazz >= baselineJazz + 8);
    NT_VERIFY(nt::writeFile(temporary.filePath("picks.json"), muzaiten::native::dumpJson(Json::object({
        {"rng_seed", 1702},
        {"pick_total", 40},
        {"baseline_jazz", baselineJazz},
        {"seeded_jazz", seededJazz},
        {"baseline", std::move(baselinePicks)},
        {"seeded", std::move(seededPicks)},
        {"absent_genre", std::move(absentPicks)},
    }), 4)));
    (void)cli(b, {"radio-taste", "remove", "Source taste"});
    NT_VERIFY(TasteProfiles::load(&seeds, &error));
    NT_VERIFY(seeds.empty());
    NT_VERIFY(!seeded.tasteProfileName().empty());
    seeded.setTasteProfile({}, {});
    NT_VERIFY(seeded.tasteProfileName().empty());
    m_evidence.clear();
}

void TasteProfileTest::exportsWithoutHardLinks()
{
    nt::TempDir temporary;
    NT_VERIFY(temporary.isValid());
    TasteProfile profile;
    profile.genres = {{"jazz", 1.0}};
    std::string preview;
    std::string error;
    NT_VERIFY(TasteProfiles::encode(profile, &preview, &error));
    for (const int code : {EPERM, ENOSYS}) {
        const auto path = temporary.filePath("taste-" + std::to_string(code) + ".json").string();
        linkError = code;
        const bool written = TasteProfiles::write(path, preview, false, &error);
        linkError = 0;
        NT_VERIFY2(written, error);
        NT_COMPARE(readFileOrEmpty(path), preview);
    }
}

void TasteProfileTest::seedStoreLimits()
{
    auto temporary = makeTempDir("taste-store-", "store-");
    NT_VERIFY(temporary.isValid());
    const auto root = temporary.path();
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", root.string());
    const std::filesystem::path store = TasteProfiles::storagePath();
    std::error_code ec;
    std::filesystem::create_directories(store.parent_path(), ec);
    NT_VERIFY(!ec);

    std::string encoded;
    std::string error;
    NT_VERIFY2(TasteProfiles::encode(nearLimitProfile(76), &encoded, &error), error);
    NT_VERIFY(encoded.size() > 60 * 1024 && static_cast<std::int64_t>(encoded.size()) <= TasteProfiles::MaximumBytes);
    const auto profilePath = root / "near-limit.json";
    NT_VERIFY(nt::writeFile(profilePath, encoded));

    // Every import of a valid seed exits 0, and list, remove and further imports
    // keep working with 31 or 32 near-limit profiles in the store.
    for (int i = 1; i <= 31; ++i) {
        (void)cli(root, {"radio-taste", "import", profilePath.string(), "--name", seedName(i)});
    }
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{31});
    (void)cli(root, {"radio-taste", "import", profilePath.string(), "--name", seedName(32)});
    const std::string full = readFileOrEmpty(store);
    NT_VERIFY(full.size() <= 4 * 1024 * 1024);
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{32});

    // A 33rd seed is refused before the store is written.
    const std::string digest = nt::sha256Hex(full);
    (void)cli(root, {"radio-taste", "import", profilePath.string(), "--name", seedName(33)}, 1);
    NT_COMPARE(nt::sha256Hex(readFileOrEmpty(store)), digest);
    (void)cli(root, {"radio-taste", "remove", seedName(5)});
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{31});

    // Exchange files refused by size, syntax or the normalized bound leave the store unchanged.
    const std::string before = readFileOrEmpty(store);
    std::string oversized = encoded;
    oversized.append(static_cast<std::size_t>(TasteProfiles::MaximumBytes) + 1 - encoded.size(), ' ');
    NT_VERIFY(nt::writeFile(root / "oversized.json", oversized));
    (void)cli(root, {"radio-taste", "import", (root / "oversized.json").string(), "--name", seedName(6)}, 1);
    NT_VERIFY(nt::writeFile(root / "truncated.json", encoded.substr(0, encoded.size() - 8)));
    (void)cli(root, {"radio-taste", "import", (root / "truncated.json").string(), "--name", seedName(6)}, 1);
    // Compact input within the bound whose normalized form exceeds it is refused
    // by parse(), so reading and encoding agree.
    const std::string dense = compactExchange(nearLimitProfile(77));
    NT_VERIFY(static_cast<std::int64_t>(dense.size()) <= TasteProfiles::MaximumBytes);
    TasteProfile parsed;
    NT_VERIFY(!TasteProfiles::parse(dense, &parsed, &error));
    NT_VERIFY(nt::writeFile(root / "dense.json", dense));
    (void)cli(root, {"radio-taste", "import", (root / "dense.json").string(), "--name", seedName(6)}, 1);
    NT_COMPARE(readFileOrEmpty(store), before);
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{31});
}

void TasteProfileTest::legacySeedStore()
{
    auto temporary = makeTempDir("taste-legacy-", "legacy-");
    NT_VERIFY(temporary.isValid());
    const auto root = temporary.path();
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", root.string());
    const std::filesystem::path store = TasteProfiles::storagePath();
    std::error_code ec;
    std::filesystem::create_directories(store.parent_path(), ec);
    NT_VERIFY(!ec);

    // An indented store larger than 2 MiB stays listable and removable.
    const std::string legacy = indentedSeedStore(nearLimitProfile(76), 31);
    NT_VERIFY(legacy.size() > 2 * 1024 * 1024);
    NT_VERIFY(nt::writeFile(store, legacy));
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{31});
    (void)cli(root, {"radio-taste", "remove", seedName(1)});
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{30});

    // The read bound is inclusive at 4 MiB; one byte more is refused without change.
    std::string atBound = readFileOrEmpty(store);
    atBound.append(4 * 1024 * 1024 - atBound.size(), ' ');
    NT_VERIFY(nt::writeFile(store, atBound));
    NT_COMPARE(seedNames(cli(root, {"radio-taste", "list"})).size(), std::size_t{30});
    std::string beyond = atBound;
    beyond.push_back(' ');
    NT_VERIFY(nt::writeFile(store, beyond));
    (void)cli(root, {"radio-taste", "list"}, 1);
    (void)cli(root, {"radio-taste", "remove", seedName(2)}, 1);
    NT_COMPARE(readFileOrEmpty(store), beyond);
}

void TasteProfileTest::constraintsAndSessionSnapshots()
{
    TasteProfile profile;
    profile.genres.emplace("jazz", 1.0);
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 12; ++i) {
        TrackScorer::Candidate candidate;
        candidate.path = std::to_string(i);
        candidate.songKey = i == 11 ? "0" : candidate.path;
        candidate.artistFolded = std::to_string(i % 4);
        candidate.albumKey = std::to_string(i % 2);
        candidate.genresFolded = {"jazz"};
        pool.push_back(std::move(candidate));
    }
    pool = RadioFilters::excludeFlaggedCandidates(pool, {"7"});
    std::mt19937_64 rng(77);
    RadioSession session(pool, {}, {}, 30, 100, &rng);
    session.setTasteProfile("Snapshot seed", profile);
    auto copy = session;
    const auto resolve = [](const std::string &path) { Track track; track.path = path; return track; };
    const auto picks = copy.nextTracks(12, {"0"}, resolve);
    NT_VERIFY(picks.size() <= 6);
    std::map<std::string, int> albums;
    for (std::size_t i = 0; i < picks.size(); ++i) {
        const auto candidate = *std::find_if(pool.begin(), pool.end(), [&](const auto &row) { return row.path == picks[i].path; });
        NT_VERIFY(candidate.path != "0" && candidate.path != "11"
            && candidate.path != "7");
        NT_VERIFY(++albums[candidate.albumKey] <= 3);
        for (std::size_t previous = i > 3 ? i - 3 : 0; previous < i; ++previous) {
            const auto prior = std::find_if(pool.begin(), pool.end(), [&](const auto &row) { return row.path == picks[previous].path; });
            NT_VERIFY(prior->artistFolded != candidate.artistFolded);
        }
    }
    RadioSession restored(pool, {}, {}, 30, 100, &rng);
    restored.restoreConstraintState(session.constraintState());
    NT_COMPARE(restored.tasteProfileName(), session.tasteProfileName());
    NT_COMPARE(restored.tasteProfileBytes(), session.tasteProfileBytes());
    const auto restoredPicks = restored.nextTracks(1, {}, resolve);
    NT_COMPARE(restoredPicks.size(), std::size_t{1});
    NT_VERIFY(restored.reasonFor(restoredPicks[0].path).contains("Snapshot seed"));
    auto oldState = session.constraintState();
    oldState.erase("tasteSeed");
    RadioSession oldSession(pool, {}, {}, 30, 100, &rng);
    oldSession.restoreConstraintState(oldState);
    NT_VERIFY(oldSession.tasteProfileName().empty());
    NT_COMPARE(oldSession.nextTracks(1, {}, resolve).size(), std::size_t{1});
}

NT_MAIN(TasteProfileTest)
