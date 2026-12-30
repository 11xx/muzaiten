#include "test_runtime_ipc_v2_common.h"

#include "features/QueryVectorCache.h"

using namespace ipc_v2_test;

namespace {

// The query is [1, 0]. Each vector holds two little-endian floats.
constexpr const char *exactMatch = "x'0000803f00000000'";
constexpr const char *closeMatch = "x'0000803f0000003f'";
constexpr const char *looseMatch = "x'0000003f0000803f'";

struct AnalysedSong {
    std::string path;
    int group = 0;
    const char *vector = nullptr;
};

bool writeAnalysis(const std::string &path, const std::vector<AnalysedSong> &songs)
{
    auto db = muzaiten::native::SqliteDb::open(path);
    if (!db) return false;
    std::string sql =
        "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);"
        "INSERT INTO meta VALUES('schema_version','5');"
        "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL, duration_ms INTEGER,"
        " decode_hash TEXT, chromaprint_fp BLOB, content_group_id INTEGER, analyzed_at INTEGER NOT NULL,"
        " status TEXT NOT NULL DEFAULT 'ok');"
        "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);"
        "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
        " loudness_std_db REAL, spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL,"
        " spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL, energy REAL,"
        " extractor TEXT NOT NULL, version TEXT NOT NULL);"
        "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
        " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER);"
        "INSERT INTO semantic_generations VALUES(1,'clap','fixture-model','fixture-sha','fixture-revision',2,1);"
        "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER, vector BLOB,"
        " PRIMARY KEY(content_group_id, generation_id));"
        "CREATE TABLE track_neighbors(content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER, cosine REAL,"
        " generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
        " PRIMARY KEY(content_group_id, generation_id, rank));";
    for (const auto &song : songs) {
        const auto group = std::to_string(song.group);
        sql += "INSERT INTO content_groups(id) VALUES(" + group + ");"
            "INSERT INTO files VALUES('" + song.path + "',1,1,1000,NULL,NULL," + group + ",1,'ok');"
            "INSERT INTO embeddings VALUES(" + group + ",1,2," + song.vector + ");";
    }
    return db->exec(sql).has_value();
}

} // namespace

class TestSemanticQueryResults final {
public:
    NT_SUITE(TestSemanticQueryResults)
        NT_CASE(limitCountsSongsInTheLibrary)
        NT_CASE(hiddenAndMissingSongsAreLeftOut)
    NT_END_SUITE()

    static std::vector<std::string> search(RuntimeFixture &fx, int limit, Json *raw)
    {
        QueryVectorCache cache(joinPath(fx.stateRoot, "cache/semantic-query.sqlite"));
        const QueryVectorCache::Identity identity{"clap", "fixture-model", "fixture-sha", "fixture-revision", 2};
        if (!cache.store(identity, "warm piano", {1.0F, 0.0F})) return {"The query vector was not stored"};
        if (!fx.start()) return {"The runtime did not start"};
        JsonIpcClient client;
        if (!client.connectTo(fx.socketPath)) return {"No connection"};
        *raw = client.request("semantic-search-query", {{"query", "warm piano"}, {"limit", limit}}, 20000);
        std::vector<std::string> titles;
        for (const auto &row : jArr(*raw, "results")) titles.push_back(jStr(jObj(asObj(row), "track"), "title"));
        return titles;
    }

    void limitCountsSongsInTheLibrary()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        // The best match was analysed and has since left the library.
        NT_VERIFY(writeAnalysis(joinPath(fx.dataDir, "features.sqlite"), {
            {joinPath(fx.mediaDir, "gone.wav"), 1, exactMatch},
            {fx.track2Path, 2, closeMatch},
            {fx.track3Path, 3, looseMatch},
        }));
        Json raw;
        const auto titles = search(fx, 1, &raw);
        NT_VERIFY2(jBool(raw, "ok"), jDump(raw));
        NT_VERIFY2(titles == std::vector<std::string>{"Midnight Echo"}, jDump(raw));
    }

    void hiddenAndMissingSongsAreLeftOut()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const auto hidden = joinPath(fx.tempDir.pathString(), "hidden/hidden.wav");
        {
            NT_VERIFY(writeTaggedWav(hidden, "Hidden Song", "A", "A", "B", "2020", "1"));
            Database db("hide");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_COMPARE(db.markTracksMissing({fx.track1Path}), 1);
            ScanRoot root;
            root.name = "Hidden";
            root.path = joinPath(fx.tempDir.pathString(), "hidden");
            root.libraryEnabled = false;
            NT_VERIFY2(db.saveScanRoot(root), db.lastError());
            Track track = db.trackForPath(fx.track2Path);
            track.path = hidden;
            track.title = "Hidden Song";
            NT_VERIFY2(db.upsertTrack(track), db.lastError());
        }
        NT_VERIFY(writeAnalysis(joinPath(fx.dataDir, "features.sqlite"), {
            {fx.track1Path, 1, exactMatch},
            {hidden, 2, closeMatch},
            {fx.track3Path, 3, looseMatch},
        }));
        Json raw;
        const auto titles = search(fx, 0, &raw);
        NT_VERIFY2(jBool(raw, "ok"), jDump(raw));
        NT_VERIFY2(titles == std::vector<std::string>{"Neon Drift"}, jDump(raw));
    }
};

NT_MAIN(TestSemanticQueryResults)
