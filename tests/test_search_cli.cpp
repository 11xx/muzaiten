#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "cli/SearchCli.h"
#include "core/Rating.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "reco/RadioProfile.h"
#include "reco/RadioProfileExchange.h"
#include "reco/WeightLearnerData.h"
#include "scrobble/ListenHistoryStore.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <vector>

namespace nj = muzaiten::native;

namespace {

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

bool mkpath(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

void removeFileIfExists(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

std::string envString(const char *name)
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string{};
}

std::vector<std::uint8_t> hexBytes(std::string_view hex)
{
    return nj::fromHex(hex).value_or(std::vector<std::uint8_t>{});
}

Track makeTrack(const std::string &dir, const std::string &filename, const std::string &title, int rating)
{
    Track track;
    track.path = dir + "/Artist/Album/" + filename;
    track.parentDir = dir + "/Artist/Album";
    track.filename = filename;
    track.title = title;
    track.artistName = "BEGIN";
    track.albumArtistName = "BEGIN";
    track.albumTitle = "Best";
    track.trackNumber = filename.size() >= 2 ? std::stoi(filename.substr(0, 2)) : 0;
    track.rating0To100 = rating;
    track.ratingSource = Rating::Source::VorbisRating;
    track.fileSize = 10;
    track.fileMtime = 20;
    return track;
}

struct SemanticFeatureRow {
    std::string path;
    std::int64_t groupId = -1;
    std::vector<std::uint8_t> vectorBlob;
};

bool execFeatureSql(nj::SqliteDb &db, std::string_view sql, std::string *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = res.error() + ": " + std::string(sql);
    }
    return false;
}

bool createSemanticFeatureFixture(const std::filesystem::path &path,
    const std::vector<SemanticFeatureRow> &rows, std::string *error)
{
    mkpath(path.parent_path());
    removeFileIfExists(path);

    auto opened = nj::SqliteDb::open(path);
    if (!opened) {
        if (error != nullptr) *error = opened.error();
        return false;
    }
    auto &db = *opened;

    bool ok = true;
    ok = ok && execFeatureSql(db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", error);
    ok = ok && execFeatureSql(db,
                   "CREATE TABLE files("
                   " path TEXT PRIMARY KEY,"
                   " mtime INTEGER NOT NULL,"
                   " size INTEGER NOT NULL,"
                   " duration_ms INTEGER,"
                   " decode_hash TEXT,"
                   " chromaprint_fp BLOB,"
                   " content_group_id INTEGER,"
                   " analyzed_at INTEGER NOT NULL,"
                   " status TEXT NOT NULL DEFAULT 'ok')",
                   error);
    ok = ok && execFeatureSql(db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)", error);
    ok = ok && execFeatureSql(db,
                   "CREATE TABLE features("
                   " content_group_id INTEGER PRIMARY KEY,"
                   " bliss_vector BLOB NOT NULL,"
                   " tempo_bpm REAL,"
                   " loudness REAL,"
                   " energy REAL,"
                   " brightness REAL,"
                   " extractor TEXT NOT NULL,"
                   " version TEXT NOT NULL)",
                   error);
    ok = ok && execFeatureSql(db,
                   "CREATE TABLE embeddings("
                   " content_group_id INTEGER PRIMARY KEY,"
                   " model TEXT NOT NULL,"
                   " version TEXT NOT NULL,"
                   " dim INTEGER NOT NULL,"
                   " vector BLOB NOT NULL)",
                   error);
    ok = ok && execFeatureSql(db,
                   "CREATE TABLE track_neighbors("
                   " content_group_id INTEGER NOT NULL,"
                   " neighbor_group_id INTEGER NOT NULL,"
                   " rank INTEGER NOT NULL,"
                   " cosine REAL NOT NULL,"
                   " PRIMARY KEY(content_group_id, rank))",
                   error);
    ok = ok && execFeatureSql(db, "INSERT INTO meta(key, value) VALUES('schema_version', '2')", error);

    std::set<std::int64_t> groups;
    if (ok) {
        auto group = db.prepare("INSERT INTO content_groups(id) VALUES(?)");
        if (!group) {
            if (error != nullptr) *error = group.error();
            ok = false;
        } else {
            for (const SemanticFeatureRow &row : rows) {
                if (groups.contains(row.groupId)) continue;
                group->resetAndClear();
                group->bind(1, row.groupId);
                if (auto res = group->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
                groups.insert(row.groupId);
            }
        }
    }

    if (ok) {
        auto file = db.prepare(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
            "content_group_id, analyzed_at, status) VALUES(?, 1, 1, 1000, ?, ?, ?, 1000, 'ok')");
        auto embedding = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(?, 'fixture-model', 'fixture-version', ?, ?)");
        if (!file || !embedding) {
            if (error != nullptr) *error = !file ? file.error() : embedding.error();
            ok = false;
        } else {
            const auto fp = hexBytes("01020304");
            for (const SemanticFeatureRow &row : rows) {
                file->resetAndClear();
                file->bind(1, std::string_view(row.path));
                const std::string hash = "hash-" + std::to_string(row.groupId);
                file->bind(2, std::string_view(hash));
                file->bindBlob(3, std::span<const std::uint8_t>(fp));
                file->bind(4, row.groupId);
                if (auto res = file->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }

                embedding->resetAndClear();
                embedding->bind(1, row.groupId);
                embedding->bind(2, static_cast<int>(row.vectorBlob.size() / sizeof(float)));
                embedding->bindBlob(3, std::span<const std::uint8_t>(row.vectorBlob));
                if (auto res = embedding->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
            }
        }
    }

    return ok;
}

std::string muzaitenCommandPath()
{
    return (nt::executableDir().parent_path() / "muzaiten").string();
}

std::optional<nj::Json> runJsonCommand(const std::string &program,
    const std::vector<std::string> &arguments, std::string *error)
{
    const auto res = nt::runProcess(program, arguments, 10000);
    if (!res.error.empty() || res.timedOut) {
        *error = res.timedOut ? "timed out" : res.error;
        return std::nullopt;
    }
    if (res.termSignal != 0 || res.exitCode != 0) {
        *error = res.stderrData;
        return std::nullopt;
    }
    auto parsed = nj::parseJson(res.stdoutData);
    if (!parsed) {
        *error = parsed.error();
        return std::nullopt;
    }
    return std::move(*parsed);
}

Track radioLearnTrack(const std::string &path)
{
    Track track;
    track.path = path;
    track.title = std::filesystem::path(path).stem().string();
    track.artistName = "Radio Fixture";
    track.albumArtistName = track.artistName;
    track.albumTitle = "Learn";
    track.durationMs = 240000;
    return track;
}

std::vector<ListenHistoryStore::RadioPickComponent> pickComponents(const std::string &name, double value)
{
    return {{name, value}};
}

void recordRadioPick(ListenHistoryStore &store,
    const Track &track,
    std::int64_t occurredAtSecs,
    const std::vector<ListenHistoryStore::RadioPickComponent> &components)
{
    ListenHistoryStore::RadioPickEvent pick;
    pick.occurredAtSecs = occurredAtSecs;
    pick.track = track;
    pick.sessionKind = "fixture";
    pick.exploration0To100 = 30;
    pick.weightsJson = "{}";
    pick.components = components;
    for (const ListenHistoryStore::RadioPickComponent &component : components) {
        pick.score += component.value;
    }
    NT_VERIFY(store.recordRadioPick(pick));
}

void recordQueueRemoval(ListenHistoryStore &store,
    const Track &track,
    std::int64_t occurredAtSecs,
    bool wasRadioPick,
    bool wasUnheard)
{
    ListenHistoryStore::QueueRemovalEvent removal;
    removal.occurredAtSecs = occurredAtSecs;
    removal.track = track;
    removal.wasRadioPick = wasRadioPick;
    removal.wasUnheard = wasUnheard;
    removal.radioActive = true;
    NT_VERIFY(store.recordQueueRemoval(removal));
}

void recordPlayEvent(ListenHistoryStore &store,
    const Track &track,
    std::int64_t startedAtSecs,
    const std::string &source,
    const std::string &outcome,
    std::int64_t playedMs,
    std::int64_t durationMs)
{
    ListenHistoryStore::PlayEvent event;
    event.startedAtSecs = startedAtSecs;
    event.endedAtSecs = startedAtSecs + 60;
    event.playedMs = playedMs;
    event.durationMs = durationMs;
    event.outcome = outcome;
    event.source = source;
    event.shuffleMode = "radio";
    event.sessionId = "radio-learn-fixture";
    event.track = track;
    NT_VERIFY(store.recordPlayEvent(event) > 0);
}

void createRadioLearnFixture(const std::string &dataDir)
{
    mkpath(dataDir);
    const std::string libraryPath = (std::filesystem::path(dataDir) / "library.sqlite").string();
    const std::string historyPath = (std::filesystem::path(dataDir) / "history.sqlite").string();
    removeFileIfExists(historyPath);
    removeFileIfExists(historyPath + "-wal");
    removeFileIfExists(historyPath + "-shm");

    Database db("radio-learn-library-" + nt::randomUuid());
    NT_VERIFY2(db.open(libraryPath), db.lastError());

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    const Track early = radioLearnTrack(dataDir + "/early.flac");
    const Track finished = radioLearnTrack(dataDir + "/finished.flac");
    const Track late = radioLearnTrack(dataDir + "/late.flac");
    const Track unmatched = radioLearnTrack(dataDir + "/unmatched.flac");

    recordRadioPick(store, early, 1000, pickComponents("genre", 3.0));
    recordPlayEvent(store, early, 900, "radio", "finished", 240000, 240000);
    recordPlayEvent(store, early, 1005, "queue_auto", "skipped", 1000, 240000);
    recordPlayEvent(store, early, 1010, "radio", "skipped", 30000, 240000);

    recordRadioPick(store, finished, 2000, pickComponents("rating", 1.5));
    recordPlayEvent(store, finished, 2010, "radio", "finished", 240000, 240000);

    recordRadioPick(store, late, 3000, pickComponents("rating", 1.5));
    recordPlayEvent(store, late, 3010, "radio", "skipped", 200000, 240000);

    recordRadioPick(store, unmatched, 4000, pickComponents("genre", 3.0));
    recordPlayEvent(store, unmatched, 4000 + 12 * 60 * 60 + 1, "radio", "skipped", 1000, 240000);

    const Track removed = radioLearnTrack(dataDir + "/removed.flac");
    recordRadioPick(store, removed, 5000, pickComponents("genre", 3.0));
    recordQueueRemoval(store, removed, 5100, true, true);
}

} // namespace

// End-to-end exercise of the standalone CLI search index path: build-from-DB on
// a cache miss, reuse on a hit, detect staleness after a change, and rebuild on
// --refresh.
class SearchCliTest final {
public:
    NT_SUITE(SearchCliTest)
        NT_CASE(buildsReusesAndRefreshes)
        NT_CASE(streamRecordsYieldsEverything)
        NT_CASE(cliOutputMatchesWarmCacheAndRefresh)
        NT_CASE(fzfRecordsMatchWarmCacheAndRefresh)
        NT_CASE(streamRecordsStopsAfterCorruptCacheOutput)
        NT_CASE(streamRecordsRebuildsStaleCacheWithoutDuplicateRows)
        NT_CASE(clearCacheRemovesFile)
        NT_CASE(semanticSearchRanksInjectedQueryVector)
        NT_CASE(semanticSearchWithoutEmbedderReportsCleanError)
        NT_CASE(radioLearnLoaderJoinsUnheardQueueRemovals)
        NT_CASE(radioLearnDryRunAndSaveUseJoinedTelemetry)
        NT_CASE(radioProfileExchangeUsesLocalFiles)
        NT_CASE(radioWeightCommandsUseProfilesAndMigrateLegacyWeights)
    NT_END_SUITE()

private:
    nt::TempDir m_temp;
    std::optional<nt::ScopedEnv> m_dataDirEnv;
    std::optional<nt::ScopedEnv> m_cacheDirEnv;
    std::optional<nt::ScopedEnv> m_configDirEnv;

public:
    void initTestCase()
    {
        NT_VERIFY(m_temp.isValid());
        // Isolate AppPaths to the temp dir so we never touch real data/cache.
        m_dataDirEnv.emplace("MUZAITEN_DATA_DIR", m_temp.filePathString("data"));
        m_cacheDirEnv.emplace("MUZAITEN_CACHE_DIR", m_temp.filePathString("cache"));
        m_configDirEnv.emplace("MUZAITEN_CONFIG_DIR", m_temp.filePathString("config"));
    }

    void cleanupTestCase()
    {
        m_configDirEnv.reset();
        m_cacheDirEnv.reset();
        m_dataDirEnv.reset();
    }

    void buildsReusesAndRefreshes()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        {
            Database db("cli-setup-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPath), db.lastError());
            Track t = makeTrack(m_temp.pathString(), "01.flac", "三線の花", 80);
            t.titleSort = "Sanshin no Hana";
            NT_VERIFY2(db.upsertTrack(t), db.lastError());
            NT_VERIFY2(db.upsertTrack(makeTrack(m_temp.pathString(), "02.flac", "Hello", 60)),
                db.lastError());
        }

        NT_VERIFY(!nt::fileExists(SearchCli::cachePath())); // nothing cached yet

        // Cold: builds from the DB, writes the cache, romaji query matches kanji.
        Search::SearchIndex idx;
        const SearchCli::LoadResult cold = SearchCli::loadIndex(StoreGeneration::select().library(), idx, /*forceRefresh=*/false);
        NT_VERIFY2(cold.ok, cold.error);
        NT_VERIFY(cold.rebuilt);
        NT_VERIFY(!cold.usedCache);
        NT_COMPARE(idx.size(), 2);
        NT_VERIFY(nt::fileExists(SearchCli::cachePath()));
        int total = 0;
        NT_COMPARE(idx.match(Search::SearchQuery::parse("sanshin"), false, {}, &total).size(), std::size_t{1});

        // Warm: loads from the cache, not stale.
        Search::SearchIndex idx2;
        const SearchCli::LoadResult warm = SearchCli::loadIndex(StoreGeneration::select().library(), idx2, false);
        NT_VERIFY(warm.ok);
        NT_VERIFY(warm.usedCache);
        NT_VERIFY(!warm.wasStale);
        NT_VERIFY(!warm.rebuilt);
        NT_COMPARE(idx2.size(), 2);

        {
            Database db("cli-retag-" + nt::randomUuid());
            NT_VERIFY(db.open(dbPath));
            NT_VERIFY(db.upsertTrack(makeTrack(m_temp.pathString(), "02.flac", "Changed", 60)));
        }
        Search::SearchIndex retagged;
        const auto automatic = SearchCli::loadIndex(StoreGeneration::select().library(), retagged, false);
        NT_VERIFY(automatic.rebuilt);
        NT_COMPARE(retagged.match(Search::SearchQuery::parse("Changed"), false, {}).size(), std::size_t{1});

        // Adding a track refreshes the cache automatically.
        {
            Database db("cli-add-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPath), db.lastError());
            NT_VERIFY2(db.upsertTrack(makeTrack(m_temp.pathString(), "03.flac", "Third", 40)),
                db.lastError());
        }
        Search::SearchIndex idx3;
        const SearchCli::LoadResult stale = SearchCli::loadIndex(StoreGeneration::select().library(), idx3, false);
        NT_VERIFY(stale.rebuilt);
        NT_VERIFY(stale.wasStale);
        NT_COMPARE(idx3.size(), 3);

        // --refresh rebuilds from the DB and clears staleness.
        Search::SearchIndex idx4;
        const SearchCli::LoadResult refreshed = SearchCli::loadIndex(StoreGeneration::select().library(), idx4, /*forceRefresh=*/true);
        NT_VERIFY(refreshed.rebuilt);
        NT_VERIFY(!refreshed.wasStale);
        NT_COMPARE(idx4.size(), 3);

        // After the refresh write, a plain load is fresh again.
        Search::SearchIndex idx5;
        const SearchCli::LoadResult afterRefresh = SearchCli::loadIndex(StoreGeneration::select().library(), idx5, false);
        NT_VERIFY(afterRefresh.usedCache);
        NT_VERIFY(!afterRefresh.wasStale);
        NT_COMPARE(idx5.size(), 3);
    }

    void streamRecordsYieldsEverything()
    {
        // The prior test left 3 tracks + a fresh cache. Streaming must yield them
        // all (from the cache), and again when forced to rebuild from the DB.
        int fromCache = 0;
        bool sawSanshin = false;
        std::vector<Search::SearchRecord> cachedRecords;
        const SearchCli::LoadResult cached = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&](const Search::SearchRecord &r) {
                ++fromCache;
                cachedRecords.push_back(r);
                if (r.normTitle.find("sanshin") != std::string::npos) {
                    sawSanshin = true;
                }
            },
            /*forceRefresh=*/false);
        NT_VERIFY(cached.ok);
        NT_VERIFY(cached.usedCache);
        NT_COMPARE(fromCache, 3);
        NT_VERIFY(sawSanshin); // folded norm survived the streaming deserialize

        int fromDb = 0;
        std::vector<Search::SearchRecord> rebuiltRecords;
        const SearchCli::LoadResult rebuilt = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&](const Search::SearchRecord &r) {
                ++fromDb;
                rebuiltRecords.push_back(r);
            }, /*forceRefresh=*/true);
        NT_VERIFY(rebuilt.ok);
        NT_VERIFY(rebuilt.rebuilt);
        NT_COMPARE(fromDb, 3);
        NT_COMPARE(cachedRecords.size(), rebuiltRecords.size());
        for (std::size_t i = 0; i < cachedRecords.size(); ++i) {
            const Search::SearchRecord &a = cachedRecords[i];
            const Search::SearchRecord &b = rebuiltRecords[i];
#define COMPARE_STREAMED_FIELD(field) NT_COMPARE(a.field, b.field)
            COMPARE_STREAMED_FIELD(title);
            COMPARE_STREAMED_FIELD(artistName);
            COMPARE_STREAMED_FIELD(albumArtistName);
            COMPARE_STREAMED_FIELD(albumTitle);
            COMPARE_STREAMED_FIELD(date);
            COMPARE_STREAMED_FIELD(filename);
            COMPARE_STREAMED_FIELD(path);
            COMPARE_STREAMED_FIELD(normTitle);
            COMPARE_STREAMED_FIELD(normArtist);
            COMPARE_STREAMED_FIELD(normAlbumArtist);
            COMPARE_STREAMED_FIELD(normAlbum);
            COMPARE_STREAMED_FIELD(normFilename);
            COMPARE_STREAMED_FIELD(normPath);
            COMPARE_STREAMED_FIELD(durationMs);
            COMPARE_STREAMED_FIELD(rating0To100);
            COMPARE_STREAMED_FIELD(sampleRateHz);
            COMPARE_STREAMED_FIELD(bitrateKbps);
            COMPARE_STREAMED_FIELD(channels);
            COMPARE_STREAMED_FIELD(bitDepth);
            COMPARE_STREAMED_FIELD(codec);
            COMPARE_STREAMED_FIELD(trackNumber);
            COMPARE_STREAMED_FIELD(discNumber);
            COMPARE_STREAMED_FIELD(fileMtime);
            COMPARE_STREAMED_FIELD(fileSize);
            COMPARE_STREAMED_FIELD(source);
#undef COMPARE_STREAMED_FIELD
        }
    }

    void cliOutputMatchesWarmCacheAndRefresh()
    {
        const auto runSearch = [](const std::vector<std::string> &arguments, std::string &output, std::string &failure) {
            const auto res = nt::runProcess(muzaitenCommandPath(), arguments, 10000);
            if (res.timedOut || !res.error.empty()) {
                failure = res.timedOut ? "timed out" : res.error;
                return false;
            }
            output = res.stdoutData;
            if (res.termSignal != 0 || res.exitCode != 0) {
                failure = res.stderrData;
                return false;
            }
            return true;
        };

        std::string warmTsv;
        std::string refreshedTsv;
        std::string failure;
        NT_VERIFY2(runSearch({"search"}, warmTsv, failure), failure);
        NT_VERIFY2(runSearch({"search", "--refresh"}, refreshedTsv, failure), failure);
        NT_COMPARE(warmTsv, refreshedTsv);

        std::string warmJson;
        std::string refreshedJson;
        NT_VERIFY2(runSearch({"--json", "search"}, warmJson, failure), failure);
        NT_VERIFY2(runSearch({"--json", "search", "--refresh"}, refreshedJson, failure), failure);
        NT_COMPARE(warmJson, refreshedJson);
    }

    void fzfRecordsMatchWarmCacheAndRefresh()
    {
        const std::string ctlPath = muzaitenCommandPath();
        const auto scriptPath = nt::findExecutable("script");
        NT_VERIFY2(nt::fileExists(ctlPath), ctlPath);
        if (!scriptPath.has_value()) NT_SKIP("util-linux script is needed for the fzf PTY fixture");

        const std::filesystem::path fakeBin = m_temp.filePath("fake-bin");
        NT_VERIFY(mkpath(fakeBin));
        const std::filesystem::path fakeFzf = fakeBin / "fzf";
        const std::string fakeFzfSource = "#!/bin/sh\nexec /usr/bin/cat > \"$MUZAITEN_FZF_CAPTURE\"\n";
        NT_VERIFY(nt::writeFile(fakeFzf, fakeFzfSource));
        NT_COMPARE(::chmod(fakeFzf.c_str(), 0755), 0);

        const auto capturePicker = [&](const std::string &capturePath, bool refresh, std::string &failure) {
            nt::ProcessSpec spec;
            spec.executable = scriptPath->string();
            spec.args = {
                "--quiet", "--return", "--command",
                "\"" + ctlPath + "\" search" + (refresh ? " --refresh" : ""),
                "/dev/null",
            };
            spec.env = {
                {"PATH", fakeBin.string() + ":" + envString("PATH")},
                {"MUZAITEN_FZF_CAPTURE", capturePath},
            };
            const auto res = nt::runProcess(spec, 10000);
            if (res.timedOut || !res.error.empty()) {
                failure = res.timedOut ? "timed out" : res.error;
                return false;
            }
            if (res.termSignal != 0 || res.exitCode != 0) {
                failure = res.stderrData;
                return false;
            }
            return nt::fileExists(capturePath);
        };

        std::string failure;
        const std::filesystem::path warmPath = m_temp.filePath("fzf-warm.bin");
        const std::filesystem::path refreshedPath = m_temp.filePath("fzf-refreshed.bin");
        NT_VERIFY2(capturePicker(warmPath.string(), false, failure), failure);
        const auto warm = nt::readFileBytes(warmPath);
        NT_VERIFY(warm.has_value());
        NT_VERIFY2(capturePicker(refreshedPath.string(), true, failure), failure);
        const auto refreshed = nt::readFileBytes(refreshedPath);
        NT_VERIFY(refreshed.has_value());
        NT_VERIFY(!warm->empty());
        NT_COMPARE(*warm, *refreshed);
    }

    void streamRecordsStopsAfterCorruptCacheOutput()
    {
        const std::filesystem::path cachePath = SearchCli::cachePath();
        auto bytes = nt::readFileBytes(cachePath);
        NT_VERIFY(bytes.has_value() && !bytes->empty());
        bytes->push_back(static_cast<std::uint8_t>('x'));
        NT_VERIFY(nt::writeFile(cachePath, *bytes));

        int rows = 0;
        const SearchCli::LoadResult corrupt = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&rows](const Search::SearchRecord &) { ++rows; }, /*forceRefresh=*/false);
        NT_VERIFY(!corrupt.ok);
        NT_VERIFY(!corrupt.usedCache);
        NT_VERIFY(!corrupt.rebuilt);
        NT_COMPARE(corrupt.trackCount, 3);
        NT_COMPARE(rows, 3);
        NT_COMPARE(corrupt.error, std::string("Search cache is corrupt; retry with --refresh"));

        int refreshedRows = 0;
        const SearchCli::LoadResult refreshed = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&refreshedRows](const Search::SearchRecord &) { ++refreshedRows; }, /*forceRefresh=*/true);
        NT_VERIFY(refreshed.ok);
        NT_VERIFY(refreshed.rebuilt);
        NT_COMPARE(refreshedRows, 3);
    }

    void streamRecordsRebuildsStaleCacheWithoutDuplicateRows()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        {
            Database db("cli-stream-stale-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPath), db.lastError());
            NT_VERIFY2(db.upsertTrack(makeTrack(m_temp.pathString(), "04.flac", "Fourth", 20)),
                db.lastError());
        }

        std::vector<Search::SearchRecord> records;
        const SearchCli::LoadResult stale = SearchCli::streamRecords(StoreGeneration::select().library(),
            [&records](const Search::SearchRecord &record) { records.push_back(record); },
            /*forceRefresh=*/false);
        NT_VERIFY2(stale.ok, stale.error);
        NT_VERIFY(stale.wasStale);
        NT_VERIFY(stale.rebuilt);
        NT_VERIFY(!stale.usedCache);
        NT_COMPARE(stale.trackCount, 4);
        NT_COMPARE(records.size(), std::size_t{4});
        const auto fourthCount = std::count_if(records.cbegin(), records.cend(),
            [](const Search::SearchRecord &record) { return record.title == "Fourth"; });
        NT_COMPARE(static_cast<int>(fourthCount), 1);
    }

    void clearCacheRemovesFile()
    {
        // The previous test left a cache in place.
        NT_VERIFY(nt::fileExists(SearchCli::cachePath()));
        std::string path;
        NT_VERIFY(SearchCli::clearCache(&path));
        NT_COMPARE(path, SearchCli::cachePath());
        NT_VERIFY(!nt::fileExists(SearchCli::cachePath()));
        NT_VERIFY(!SearchCli::clearCache(nullptr)); // already gone
    }

    void semanticSearchRanksInjectedQueryVector()
    {
        const std::string dbPath = StoreGeneration::select().library().path();
        Track warm = makeTrack(m_temp.pathString(), "10.flac", "Warm Piano", 70);
        warm.artistName = "Alpha";
        warm.albumArtistName = "Alpha";
        warm.albumTitle = "Late Room";
        warm.codec = "flac";
        warm.bitDepth = 24;
        warm.sampleRateHz = 96000;

        Track bright = makeTrack(m_temp.pathString(), "11.flac", "Bright Synth", 70);
        bright.artistName = "Beta";
        bright.albumArtistName = "Beta";
        bright.albumTitle = "Morning";
        bright.codec = "mp3";
        bright.bitrateKbps = 320;

        {
            Database db("semantic-cli-setup-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPath), db.lastError());
            NT_VERIFY2(db.upsertTrack(warm), db.lastError());
            NT_VERIFY2(db.upsertTrack(bright), db.lastError());
        }

        std::string error;
        const std::filesystem::path featurePath = std::filesystem::path(envString("MUZAITEN_DATA_DIR")) / "features.sqlite";
        NT_VERIFY2(createSemanticFeatureFixture(featurePath,
                       {
                           {warm.path, 101, hexBytes("0000803f00000000")},
                           {bright.path, 102, hexBytes("000000000000803f")},
                       },
                       &error),
            error);

        const std::string ctlPath = muzaitenCommandPath();
        NT_VERIFY2(nt::fileExists(ctlPath), ctlPath);

        const auto ctl = nt::runProcess(ctlPath, {
            "--json",
            "semantic-search",
            "warm piano",
            "--limit",
            "1",
            "--query-vector-json",
            "[1,0]",
        }, 10000);
        NT_VERIFY2(ctl.ok(), ctl.error.empty() ? ctl.stderrData : ctl.error);

        const auto parsed = nj::parseJson(ctl.stdoutData);
        NT_VERIFY2(parsed.has_value(), parsed ? "" : parsed.error());
        NT_VERIFY(parsed->is_array());
        NT_COMPARE(parsed->size(), std::size_t{1});
        const nj::Json &result = parsed->at(0);
        NT_COMPARE(nj::getInt(result, "content_group_id"), 101);
        NT_COMPARE(nj::getString(result, "path"), warm.path);
        NT_COMPARE(nj::getString(result, "title"), warm.title);
        NT_VERIFY(nj::getDouble(result, "score") > 0.99);
    }

    void semanticSearchWithoutEmbedderReportsCleanError()
    {
        const std::string ctlPath = muzaitenCommandPath();
        NT_VERIFY2(nt::fileExists(ctlPath), ctlPath);

        const std::filesystem::path isolatedDataDir = m_temp.filePath("no-embedder-data");
        mkpath(isolatedDataDir);
        {
            Database db("semantic-no-embedder-" + nt::randomUuid());
            NT_VERIFY2(db.open((isolatedDataDir / "library.sqlite").string()), db.lastError());
        }
        std::string fixtureError;
        NT_VERIFY2(createSemanticFeatureFixture(isolatedDataDir / "features.sqlite", {}, &fixtureError),
            fixtureError);

        nt::ProcessSpec spec;
        spec.executable = ctlPath;
        spec.args = {"semantic-search", "warm piano", "--limit", "1"};
        spec.env = {
            {"PATH", m_temp.filePathString("empty-bin")},
            {"MUZAITEN_STATE_DIR", m_temp.filePathString("state")},
            {"MUZAITEN_DATA_DIR", isolatedDataDir.string()},
            {"MUZAITEN_CACHE_DIR", m_temp.filePathString("empty-cache")},
            {"XDG_DATA_HOME", m_temp.filePathString("empty-xdg")},
            {"UV_TOOL_BIN_DIR", m_temp.filePathString("empty-bin")},
        };
        spec.unsetEnv = {"MUZAITEN_FEATURES_CLAP"};

        const auto ctl = nt::runProcess(spec, 10000);
        NT_VERIFY(!ctl.timedOut && ctl.error.empty());
        NT_COMPARE(ctl.termSignal, 0);
        NT_COMPARE(ctl.exitCode, 1);
        NT_VERIFY(ctl.stderrData.find("semantic search requires a ready CLAP provider") != std::string::npos);
    }

    void radioLearnLoaderJoinsUnheardQueueRemovals()
    {
        const std::string historyPath = m_temp.filePathString("removals-history.sqlite");
        {
            ListenHistoryStore store(historyPath);
            NT_VERIFY(store.isOpen());
            const std::string root = m_temp.filePathString("removals");

            // A pick that played and was skipped early: the play label.
            const Track skipped = radioLearnTrack(root + "/skipped.flac");
            recordRadioPick(store, skipped, 1000, pickComponents("genre", 3.0));
            recordPlayEvent(store, skipped, 1010, "radio", "skipped", 30000, 240000);

            // A pick removed from the queue unheard: the removal label.
            const Track removed = radioLearnTrack(root + "/removed.flac");
            recordRadioPick(store, removed, 2000, pickComponents("rating", 1.5));
            recordQueueRemoval(store, removed, 2100, true, true);

            // Removed and then played in the window: the play wins outright.
            const Track replayed = radioLearnTrack(root + "/replayed.flac");
            recordRadioPick(store, replayed, 3000, pickComponents("genre", 3.0));
            recordQueueRemoval(store, replayed, 3050, true, true);
            recordPlayEvent(store, replayed, 3100, "radio", "finished", 240000, 240000);

            // Removals that say nothing about the pick: not radio's own row,
            // already heard, outside the window, or before the pick.
            const Track manual = radioLearnTrack(root + "/manual.flac");
            recordRadioPick(store, manual, 4000, pickComponents("genre", 3.0));
            recordQueueRemoval(store, manual, 4100, false, true);
            const Track heard = radioLearnTrack(root + "/heard.flac");
            recordRadioPick(store, heard, 5000, pickComponents("genre", 3.0));
            recordQueueRemoval(store, heard, 5100, true, false);
            const Track late = radioLearnTrack(root + "/late.flac");
            recordRadioPick(store, late, 6000, pickComponents("genre", 3.0));
            recordQueueRemoval(store, late, 6000 + WeightLearnerData::kJoinWindowSecs + 1, true, true);
            const Track before = radioLearnTrack(root + "/before.flac");
            recordRadioPick(store, before, 7000, pickComponents("genre", 3.0));
            recordQueueRemoval(store, before, 6990, true, true);
        }

        const WeightLearnerData::LoadResult load = WeightLearnerData::loadSamplesFromFile(makeStoreFile(historyPath));
        NT_VERIFY2(load.error.empty(), load.error);
        NT_COMPARE(load.playSamples, 2);
        NT_COMPARE(load.removalSamples, 1);
        NT_COMPARE(load.samples.size(), std::size_t{3});
        NT_COMPARE(load.skippedInvalidWeights, 0);
        NT_COMPARE(load.skippedNoSignals, 0);

        // Play samples come first, in pick order; removal samples follow.
        NT_VERIFY(load.samples.at(0).earlySkip);
        NT_COMPARE(load.samples.at(0).weight, 1.0);
        NT_VERIFY(load.samples.at(0).features.contains("genre"));
        NT_VERIFY(!load.samples.at(1).earlySkip);
        NT_COMPARE(load.samples.at(1).weight, 1.0);
        NT_VERIFY(load.samples.at(2).earlySkip);
        NT_COMPARE(load.samples.at(2).weight, WeightLearnerData::kRemovalWeight);
        NT_COMPARE(WeightLearnerData::kRemovalWeight, 0.5);
        NT_VERIFY(load.samples.at(2).features.contains("rating"));
    }

    void radioLearnDryRunAndSaveUseJoinedTelemetry()
    {
        const std::string dataDir = envString("MUZAITEN_DATA_DIR");
        removeFileIfExists(RadioProfileStore::storagePath());
        createRadioLearnFixture(dataDir);
        const WeightLearnerData::LoadResult load =
            WeightLearnerData::loadSamplesFromFile(makeStoreFile((std::filesystem::path(dataDir) / "history.sqlite").string()));
        NT_VERIFY2(load.error.empty(), load.error);
        NT_COMPARE(load.samples.size(), std::size_t{4});
        NT_COMPARE(load.playSamples, 3);
        NT_COMPARE(load.removalSamples, 1);
        NT_COMPARE(WeightLearnerData::kJoinWindowSecs, 12 * 60 * 60);
        int earlySkips = 0;
        for (const WeightLearner::Sample &sample : load.samples) {
            if (sample.earlySkip) ++earlySkips;
        }
        NT_COMPARE(earlySkips, 2);

        const std::string ctlPath = muzaitenCommandPath();
        NT_VERIFY2(nt::fileExists(ctlPath), ctlPath);

        const auto dryRun = nt::runProcess(ctlPath, {
            "--json", "radio-learn", "--dry-run", "--min-samples", "3",
        }, 10000);
        NT_VERIFY2(dryRun.ok(), dryRun.error.empty() ? dryRun.stderrData : dryRun.error);

        const auto dryParsed = nj::parseJson(dryRun.stdoutData);
        NT_VERIFY2(dryParsed.has_value(), dryParsed ? "" : dryParsed.error());
        const nj::Json &dry = *dryParsed;
        NT_VERIFY(nj::getBool(dry, "dry_run"));
        NT_COMPARE(nj::getInt(dry, "sample_count"), 4);
        NT_COMPARE(nj::getInt(dry, "positive_labels"), 2);
        NT_COMPARE(nj::getInt(dry, "play_samples"), 3);
        NT_COMPARE(nj::getInt(dry, "removal_samples"), 1);
        NT_COMPARE(nj::getDouble(dry, "removal_weight"), WeightLearnerData::kRemovalWeight);
        NT_COMPARE(nj::getInt(dry, "join_window_seconds"), 12 * 60 * 60);
        NT_VERIFY(!nj::getArrayOrEmpty(dry, "components").empty());

        NT_VERIFY(!nt::fileExists(RadioProfileStore::storagePath()));

        const auto save = nt::runProcess(ctlPath, {
            "--json", "radio-learn", "--min-samples", "3",
        }, 10000);
        NT_VERIFY2(save.ok(), save.error.empty() ? save.stderrData : save.error);

        const auto saveParsed = nj::parseJson(save.stdoutData);
        NT_VERIFY2(saveParsed.has_value(), saveParsed ? "" : saveParsed.error());
        const nj::Json &saved = *saveParsed;
        NT_VERIFY(!nj::getBool(saved, "dry_run"));
        NT_VERIFY(nj::getString(saved, "profile").starts_with("learned-"));
        NT_COMPARE(nj::getInt(saved, "sample_count"), 4);
        NT_COMPARE(nj::getInt(saved, "positive_labels"), 2);
        NT_COMPARE(nj::getInt(saved, "removal_samples"), 1);

        RadioProfileStore profiles;
        NT_VERIFY(profiles.load());
        NT_COMPARE(profiles.profiles().size(), std::size_t{2});
        NT_COMPARE(profiles.activeProfileName(), std::string("Default"));
        const std::string savedProfileName = nj::getString(saved, "profile");
        const auto learned = std::find_if(profiles.profiles().cbegin(), profiles.profiles().cend(),
            [&savedProfileName](const RadioProfile &profile) {
                return profile.name == savedProfileName;
            });
        NT_VERIFY(learned != profiles.profiles().cend());
        NT_COMPARE(learned->origin, RadioProfile::Origin::Learned);
        NT_COMPARE(learned->weights.genreWeight,
            nj::getDouble(nj::getObjectOrEmpty(saved, "suggested"), "genreWeight"));
    }

    void radioProfileExchangeUsesLocalFiles()
    {
        const std::string ctl = muzaitenCommandPath();
        NT_VERIFY(nt::fileExists(ctl));
        nt::TempDir isolated;
        NT_VERIFY(isolated.isValid());
        const std::string sender = isolated.filePathString("sender");
        const std::string recipient = isolated.filePathString("recipient");
        const std::string input = isolated.filePathString("profile.json");
        RadioProfile profile = RadioProfileStore::defaultProfile();
        profile.name = "Evening";
        profile.weights.audioWeight = 4.25;
        profile.sessionDecay = {14, 1.0, 0.3, 0.6};
        std::string error;
        NT_VERIFY(RadioProfileExchange::write(input, profile, false, false, &error));

        std::string output;
        const auto refusal = [&] {
            const auto reply = nj::parseJson(output);
            return reply ? nj::getString(*reply, "error") : std::string{};
        };
        const auto run = [&](const std::string &root, const std::vector<std::string> &arguments) {
            nt::ProcessSpec spec;
            spec.executable = ctl;
            spec.args = {"--json", "radio-weights"};
            spec.args.insert(spec.args.end(), arguments.begin(), arguments.end());
            spec.env = {{"MUZAITEN_STATE_ROOT", root}};
            spec.unsetEnv = {
                "MUZAITEN_CONFIG_DIR", "MUZAITEN_DATA_DIR",
                "MUZAITEN_STATE_DIR", "MUZAITEN_CACHE_DIR",
                "MUZAITEN_DEV_STATE",
            };
            const auto res = nt::runProcess(spec, 10000);
            if (res.timedOut || !res.error.empty() || res.termSignal != 0) {
                return -1;
            }
            output = res.stdoutData;
            return res.exitCode;
        };
        const auto bytes = [](const std::string &path) {
            return nt::readFile(path).value_or(std::string{});
        };
        const std::string storage = recipient + "/config/radio-profiles.json";
        NT_COMPARE(run(recipient, {"import", input, "--dry-run"}), 0);
        NT_VERIFY(!nt::fileExists(storage));
        const auto outJson = nj::parseJson(output);
        const auto inJson = nj::parseJson(bytes(input));
        NT_VERIFY(outJson.has_value() && inJson.has_value());
        NT_COMPARE(nj::getObjectOrEmpty(*outJson, "profile"), *inJson);
        NT_COMPARE(run(sender, {"import", input}), 0);
        const std::string exported = isolated.filePathString("export.json");
        NT_COMPARE(run(sender, {"export", exported, "--profile", profile.name}), 0);
        NT_COMPARE(run(recipient, {"import", exported}), 0);
        const std::string before = bytes(storage);
        const std::filesystem::path liveLockPath = std::filesystem::path(recipient) / "state" / "muzaiten.lock";
        NT_VERIFY(mkpath(liveLockPath.parent_path()));
        nj::LockFile runningApp(liveLockPath);
        NT_VERIFY(runningApp.tryLock());
        NT_COMPARE(run(recipient, {"import", exported, "--replace"}), 1);
        NT_VERIFY(refusal().find("Close the running muzaiten app") != std::string::npos);
        NT_COMPARE(bytes(storage), before);
        NT_COMPARE(run(recipient, {"import", exported, "--dry-run"}), 0);
        NT_COMPARE(bytes(storage), before);
        const std::string profileName = profile.name;
        for (const std::vector<std::string> &change : std::vector<std::vector<std::string>>{
                 {"set", TrackScorer::weightsToJson(profile.weights)}, {"save", "Night"},
                 {"apply", profileName}, {"remove", profileName}}) {
            NT_VERIFY2(run(recipient, change) == 1, change.front() + " ran beside the app");
            NT_COMPARE(bytes(storage), before);
        }
        NT_COMPARE(run(recipient, {"list"}), 0);
        runningApp.unlock();
        NT_COMPARE(run(recipient, {"import", exported}), 1);
        NT_COMPARE(bytes(storage), before);
        NT_COMPARE(run(recipient, {"import", exported, "--dry-run"}), 0);
        const auto dryOut = nj::parseJson(output);
        NT_VERIFY(dryOut.has_value() && nj::getBool(*dryOut, "requires_replace"));
        NT_COMPARE(bytes(storage), before);
        NT_COMPARE(run(recipient, {"import", exported, "--replace"}), 0);
        const std::string roundTrip = isolated.filePathString("roundtrip.json");
        NT_COMPARE(run(recipient, {"export", roundTrip, "--profile", profile.name}), 0);
        NT_COMPARE(bytes(exported), bytes(roundTrip));
        NT_COMPARE(run(recipient, {"export", roundTrip, "--profile", profile.name}), 1);
        NT_COMPARE(run(recipient, {"export", roundTrip, "--profile", profile.name, "--replace"}), 0);
        const std::string after = bytes(storage);
        const auto validParsed = nj::parseJson(bytes(exported));
        NT_VERIFY(validParsed.has_value() && validParsed->is_object());
        const nj::Json &validObject = *validParsed;
        nj::Json wrongVersion = validObject;
        wrongVersion["version"] = 2;
        nj::Json unknownKey = validObject;
        unknownKey["history"] = nj::Json::array();
        nj::Json negativeWeight = validObject;
        nj::Json weights = nj::getObjectOrEmpty(negativeWeight, "weights");
        weights["genreWeight"] = -1.0;
        negativeWeight["weights"] = weights;
        nj::Json invisibleName = validObject;
        invisibleName["name"] = std::string("Evening\xE2\x80\x8B"); // U+200B
        const std::string exportedBytes = bytes(exported);
        const std::vector<std::string> invalidFiles{
            "{",
            std::string(RadioProfileExchange::MaximumBytes + 1, ' '),
            exportedBytes.substr(0, exportedBytes.size() / 2),
            wrongVersion.dump(),
            unknownKey.dump(),
            negativeWeight.dump(),
            invisibleName.dump(),
            "{\"format\":\"muzaiten-radio-profile\",\"version\":NaN}",
        };
        for (const std::string &invalid : invalidFiles) {
            const std::filesystem::path badPath = isolated.filePath("rejected.json");
            NT_VERIFY(nt::writeFile(badPath, invalid));
            NT_COMPARE(run(recipient, {"import", badPath.string()}), 1);
            NT_COMPARE(bytes(storage), after);
        }
        profile.origin = RadioProfile::Origin::Learned;
        profile.name = "Learned";
        NT_VERIFY(RadioProfileExchange::write(input, profile, true, true, &error));
        NT_COMPARE(run(sender, {"import", input}), 0);
        const std::string learned = isolated.filePathString("learned.json");
        NT_COMPARE(run(sender, {"export", learned, "--profile", profile.name}), 1);
        NT_VERIFY(refusal().find("--allow-learned") != std::string::npos);
        NT_VERIFY(!nt::fileExists(learned));
        NT_COMPARE(run(sender, {"export", learned, "--profile", profile.name, "--allow-learned"}), 0);
        NT_COMPARE(run(recipient, {"import", learned}), 0);
        const std::string learnedRoundTrip = isolated.filePathString("learned-roundtrip.json");
        NT_COMPARE(run(recipient, {"export", learnedRoundTrip, "--profile", profile.name, "--allow-learned"}), 0);
        NT_COMPARE(bytes(learned), bytes(learnedRoundTrip));
    }

    void radioWeightCommandsUseProfilesAndMigrateLegacyWeights()
    {
        const std::string dataDir = envString("MUZAITEN_DATA_DIR");
        removeFileIfExists(RadioProfileStore::storagePath());

        TrackScorer::Weights legacyWeights = TrackScorer::defaultWeights();
        legacyWeights.audioWeight = 3.5;
        Database db("radio-weights-legacy-" + nt::randomUuid());
        NT_VERIFY2(db.open((std::filesystem::path(dataDir) / "library.sqlite").string()), db.lastError());
        NT_VERIFY(db.setSetting("radio.scoringWeights", TrackScorer::weightsToJson(legacyWeights)));
        bool finished = false;
        bool persisted = false;
        db.settingsMirror()->flush({}, [&](bool ok) {
            persisted = ok;
            finished = true;
        });
        NT_TRY_VERIFY(finished);
        NT_VERIFY(persisted);

        const std::string ctlPath = muzaitenCommandPath();
        NT_VERIFY2(nt::fileExists(ctlPath), ctlPath);
        const auto run = [&ctlPath](const std::vector<std::string> &arguments, nj::Json *document) {
            std::string error;
            const auto parsed = runJsonCommand(ctlPath, arguments, &error);
            NT_VERIFY2(error.empty() && parsed.has_value(), error);
            *document = *parsed;
        };

        nj::Json document;
        run({"--json", "radio-weights", "get"}, &document);
        NT_COMPARE(nj::getString(document, "profile"), std::string("Default"));
        NT_COMPARE(nj::getDouble(nj::getObjectOrEmpty(document, "active"), "audioWeight"), legacyWeights.audioWeight);

        TrackScorer::Weights editedWeights = legacyWeights;
        editedWeights.energyWeight = 6.25;
        run({"--json", "radio-weights", "set", TrackScorer::weightsToJson(editedWeights)}, &document);
        run({"--json", "radio-weights", "save", "Night"}, &document);
        run({"--json", "radio-weights", "apply", "Night"}, &document);
        NT_COMPARE(nj::getString(document, "name"), std::string("Night"));

        run({"--json", "radio-weights", "list"}, &document);
        NT_VERIFY(document.is_array());
        NT_COMPARE(document.size(), std::size_t{2});
        NT_VERIFY(std::any_of(document.begin(), document.end(), [](const nj::Json &profile) {
            return nj::getString(profile, "name") == "Night" && nj::getBool(profile, "active");
        }));
        run({"--json", "radio-weights", "remove", "Night"}, &document);

        RadioProfileStore profiles;
        NT_VERIFY(profiles.load());
        NT_COMPARE(profiles.profiles().size(), std::size_t{1});
        NT_COMPARE(profiles.activeProfileName(), std::string("Default"));
        NT_COMPARE(profiles.activeProfile().weights.energyWeight, editedWeights.energyWeight);
        NT_COMPARE(db.setting("radio.scoringWeights"), TrackScorer::weightsToJson(legacyWeights));
    }
};

NT_MAIN(SearchCliTest)
