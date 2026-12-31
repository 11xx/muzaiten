#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "core/ScanReadWitness.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "features/FeatureStoreProvenance.h"
#include "indexer/DspVersion.h"
#include "native/BinaryStream.h"
#include "native/Deadline.h"
#include "native/SqliteDb.h"
#include "projections/FeaturesProjection.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace muzaiten::projections;

namespace {

std::vector<std::uint8_t> encodeFloatVector(const std::vector<float> &vec)
{
    std::vector<std::uint8_t> out(vec.size() * sizeof(float));
    for (std::size_t i = 0; i < vec.size(); ++i) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &vec[i], sizeof(bits));
        muzaiten::native::writeLe32(out.data() + i * 4, bits);
    }
    return out;
}

double cosineF32(const std::vector<float> &a, const std::vector<float> &b)
{
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        dot += static_cast<double>(a[i]) * static_cast<double>(b[i]);
        na += static_cast<double>(a[i]) * static_cast<double>(a[i]);
        nb += static_cast<double>(b[i]) * static_cast<double>(b[i]);
    }
    return dot / (std::sqrt(na) * std::sqrt(nb));
}

bool createSampleAudioFile(const std::filesystem::path &path, std::size_t size, char fill)
{
    return nt::writeFile(path, std::string(size, fill));
}

} // namespace

class FeaturesProjectionTest final {
public:
    NT_SUITE(FeaturesProjectionTest)
        NT_CASE(float16CosineAccuracyWithinTolerance)
        NT_CASE(preMdmProvenanceBackfillAndProjectionParity)
        NT_CASE(nativeStoreWithDeletedProvenanceIsNotBackfilled)
        NT_CASE(rankSemanticUsesMappedProjectionAndMatchesFallback)
        NT_CASE(halfReadStoreIsNotPublished)
    NT_END_SUITE()

    void float16CosineAccuracyWithinTolerance()
    {
        std::mt19937 rng(42);
        std::normal_distribution<float> dist(0.0F, 1.0F);
        constexpr std::size_t kDim = 512;

        std::vector<float> q(kDim);
        double qNormSq = 0.0;
        for (float &v : q) {
            v = dist(rng);
            qNormSq += static_cast<double>(v) * static_cast<double>(v);
        }
        const float qInv = static_cast<float>(1.0 / std::sqrt(qNormSq));
        for (float &v : q) v *= qInv;

        double maxErr = 0.0;
        for (int trial = 0; trial < 200; ++trial) {
            std::vector<float> v(kDim);
            double vNormSq = 0.0;
            for (float &x : v) {
                x = dist(rng);
                vNormSq += static_cast<double>(x) * static_cast<double>(x);
            }
            const float vInv = static_cast<float>(1.0 / std::sqrt(vNormSq));
            std::vector<std::uint16_t> h(kDim);
            for (std::size_t i = 0; i < kDim; ++i) {
                h[i] = floatToHalf(v[i] * vInv);
            }
            const double exact = cosineF32(q, v);
            const double approx = static_cast<double>(dotHalfWithFloat(h.data(), q.data(), kDim));
            maxErr = std::max(maxErr, std::abs(exact - approx));
        }
        NT_VERIFY2(maxErr < 1e-3, "max float16 cosine error = " + std::to_string(maxErr));
    }

    void preMdmProvenanceBackfillAndProjectionParity()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path fileA = dir.filePath("a.flac");
        const std::filesystem::path fileB = dir.filePath("b.flac");
        const std::filesystem::path fileC = dir.filePath("c.flac");
        NT_VERIFY(createSampleAudioFile(fileA, 1024, 'A'));
        NT_VERIFY(createSampleAudioFile(fileB, 2048, 'B'));
        NT_VERIFY(createSampleAudioFile(fileC, 3072, 'C'));

        const std::string fileAStd = fileA.string();
        const std::string fileBStd = fileB.string();
        const std::string fileCStd = fileC.string();
        const auto witA = AnalysisSource::observe(fileAStd);
        const auto witB = AnalysisSource::observe(fileBStd);
        const auto witC = AnalysisSource::observe(fileCStd);
        NT_VERIFY(witA && witB && witC);

        const std::filesystem::path dbPath = dir.filePath("features.sqlite");
        const std::string dbPathStd = dbPath.string();
        const std::string idxPathStd = dir.filePathString("features.idx");
        const std::string checkpoint(64, 'a');
        const std::vector<float> emb1 = {1.0F, 0.0F, 0.0F, 0.0F};
        const std::vector<float> emb2 = {0.8F, 0.6F, 0.0F, 0.0F};
        const std::vector<float> emb3 = {0.0F, 1.0F, 0.0F, 0.0F};

        // Build a pre-MDM v5 features.sqlite (NO analysis_file_sources / analysis_embedding_sources /
        // analysis_neighbor_graph, and NO meta.provenance_native).
        {
            auto db = muzaiten::native::SqliteDb::open(dbPath);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("PRAGMA journal_mode=WAL").has_value());
            NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '5')").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                " content_group_id INTEGER, analyzed_at INTEGER NOT NULL DEFAULT 0, status TEXT NOT NULL DEFAULT 'ok')").has_value());
            NT_VERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                " loudness_std_db REAL, spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL,"
                " spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL,"
                " energy REAL, extractor TEXT NOT NULL, version TEXT NOT NULL)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE file_features(path TEXT PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                " loudness_std_db REAL, spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL,"
                " spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL,"
                " energy REAL, extractor TEXT NOT NULL, version TEXT NOT NULL)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT NOT NULL,"
                " model TEXT NOT NULL, checkpoint_sha256 TEXT NOT NULL, feature_revision TEXT NOT NULL,"
                " vector_dim INTEGER NOT NULL, active INTEGER NOT NULL)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE embeddings(content_group_id INTEGER NOT NULL, generation_id INTEGER NOT NULL,"
                " dim INTEGER NOT NULL, vector BLOB NOT NULL, PRIMARY KEY(content_group_id, generation_id))").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE track_neighbors(content_group_id INTEGER NOT NULL, neighbor_group_id INTEGER NOT NULL,"
                " rank INTEGER NOT NULL, cosine REAL NOT NULL, generation_id INTEGER NOT NULL,"
                " algorithm_revision TEXT NOT NULL, top_k INTEGER NOT NULL,"
                " PRIMARY KEY(content_group_id, generation_id, rank))").has_value());

            const auto insertFile = [&](const std::string &p, const ScanReadWitness &w, std::int64_t gid) {
                auto cg = db->prepare("INSERT INTO content_groups(id) VALUES(?) ON CONFLICT DO NOTHING");
                NT_VERIFY(cg.has_value());
                cg->bind(1, gid);
                NT_VERIFY(cg->exec().has_value());
                auto iq = db->prepare(
                    "INSERT INTO files(path, mtime, size, content_group_id, status) VALUES(?, ?, ?, ?, 'ok')");
                NT_VERIFY(iq.has_value());
                iq->bind(1, std::string_view(p));
                iq->bind(2, static_cast<std::int64_t>(w.signature.mtimeSeconds));
                iq->bind(3, static_cast<std::int64_t>(w.signature.size));
                iq->bind(4, gid);
                NT_VERIFY(iq->exec().has_value());
            };
            insertFile(fileAStd, *witA, 10);
            insertFile(fileBStd, *witB, 20);
            insertFile(fileCStd, *witC, 30);

            // Group 10 has file_features; Group 20 has only group features (adopted).
            {
                auto ff = db->prepare(
                    "INSERT INTO file_features(path, tempo_bpm, loudness_lufs, energy, spectral_centroid_mean_hz, extractor, version)"
                    " VALUES(?, 124.0, -8.5, 0.75, 2100.0, 'muzaiten-dsp', ?)");
                NT_VERIFY(ff.has_value());
                ff->bind(1, std::string_view(fileAStd));
                ff->bind(2, std::string_view(Dsp::kDspVersion));
                NT_VERIFY(ff->exec().has_value());
            }
            {
                auto gf = db->prepare(
                    "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, energy, spectral_centroid_mean_hz, extractor, version)"
                    " VALUES(20, 98.0, -11.0, 0.40, 1450.0, 'muzaiten-dsp', ?)");
                NT_VERIFY(gf.has_value());
                gf->bind(1, std::string_view(Dsp::kDspVersion));
                NT_VERIFY(gf->exec().has_value());
            }
            {
                auto gq = db->prepare(
                    "INSERT INTO semantic_generations(id, capability, model, checkpoint_sha256, feature_revision, vector_dim, active)"
                    " VALUES(1, 'clap', 'laion-clap', ?, 'rev-1', 4, 1)");
                NT_VERIFY(gq.has_value());
                gq->bind(1, std::string_view(checkpoint));
                NT_VERIFY(gq->exec().has_value());
            }

            const auto insertEmb = [&](std::int64_t gid, const std::vector<float> &v) {
                auto eq = db->prepare(
                    "INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(?, 1, 4, ?)");
                NT_VERIFY(eq.has_value());
                eq->bind(1, gid);
                const auto blob = encodeFloatVector(v);
                eq->bindBlob(2, std::span<const std::uint8_t>(blob));
                NT_VERIFY(eq->exec().has_value());
            };
            insertEmb(10, emb1);
            insertEmb(20, emb2);
            insertEmb(30, emb3);

            NT_VERIFY(db->exec(
                "INSERT INTO track_neighbors VALUES(10, 20, 1, 0.8, 1, 'cosine-blockwise-v1', 100)").has_value());
            NT_VERIFY(db->exec(
                "INSERT INTO track_neighbors VALUES(10, 30, 2, 0.0, 1, 'cosine-blockwise-v1', 100)").has_value());
        }

        const std::string pinnedPath = dir.filePathString("pinned.sqlite");
        std::filesystem::copy_file(dbPath, pinnedPath);

        // Eligible for automatic one-time provenance backfill
        NT_VERIFY(FeatureStoreProvenance::needsBackfill(dbPathStd));
        // The desktop keeps the store open, so closing the writer leaves the log.
        const auto idle = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(idle.has_value());
        NT_VERIFY(idle->hasTable("files"));
        const auto bf = FeatureStoreProvenance::backfill(dbPathStd, {
            {fileAStd, *witA},
            {fileBStd, *witB},
            {fileCStd, *witC},
        });
        NT_COMPARE(nt::fileSize(dbPathStd + "-wal").value_or(0), 0);

        // A reader's snapshot prevents that. The upgrade succeeds without waiting.
        {
            auto reader = muzaiten::native::SqliteDb::open(pinnedPath);
            NT_VERIFY(reader.has_value());
            NT_VERIFY(reader->exec("CREATE TABLE unrelated(value INTEGER)").has_value());
            NT_VERIFY(reader->exec("BEGIN").has_value());
            NT_VERIFY(reader->hasTable("files"));
            const auto started = std::chrono::steady_clock::now();
            const auto pinned = FeatureStoreProvenance::backfill(pinnedPath, {{fileAStd, *witA}});
            NT_VERIFY2(pinned.error.empty(), pinned.error);
            NT_COMPARE(pinned.matchedFiles, std::int64_t{1});
            NT_VERIFY(std::chrono::steady_clock::now() - started < std::chrono::seconds{4});
        }
        NT_VERIFY2(bf.error.empty(), bf.error);
        NT_VERIFY(bf.attempted);
        NT_COMPARE(bf.matchedFiles, std::int64_t{3});
        NT_COMPARE(bf.matchedScalars, std::int64_t{2});
        NT_COMPARE(bf.matchedEmbeddings, std::int64_t{3});
        NT_VERIFY(bf.matchedNeighborGraph);

        // Second check must be a no-op
        NT_VERIFY(!FeatureStoreProvenance::needsBackfill(dbPathStd));
        const auto bf2 = FeatureStoreProvenance::backfill(dbPathStd, {{fileAStd, *witA}});
        NT_VERIFY(!bf2.attempted);
        NT_VERIFY(bf2.skippedAlreadyDone);

        // Build and open qualified FeaturesProjection
        std::string buildErr;
        NT_VERIFY2(FeaturesProjection::build(dbPathStd, idxPathStd, /*qualifiedMode=*/true, &buildErr), buildErr);
        OpenFailure failure = OpenFailure::None;
        const auto proj = FeaturesProjection::open(dbPathStd, idxPathStd, /*qualifiedMode=*/true, {}, &failure);
        NT_VERIFY(proj != nullptr);
        NT_COMPARE(failure, OpenFailure::None);
        NT_COMPARE(proj->groupCount(), std::size_t{3});
        NT_COMPARE(proj->embeddingCount(), std::size_t{3});
        NT_COMPARE(proj->vectorDimension(), 4);
        NT_COMPARE(proj->neighborEdgeCount(), std::size_t{2});
        NT_COMPARE(proj->neighborTopK(), 100);

        // Scalars parity (both file_features and adopted features)
        const auto s10 = proj->scalarsForGroup(10);
        NT_VERIFY(s10.valid);
        NT_VERIFY(std::abs(s10.tempoBpm - 124.0) < 1e-4);
        NT_VERIFY(std::abs(s10.energy - 0.75) < 1e-4);
        const auto s20 = proj->scalarsForGroup(20);
        NT_VERIFY(s20.valid);
        NT_VERIFY(std::abs(s20.tempoBpm - 98.0) < 1e-4);
        NT_VERIFY(std::abs(s20.energy - 0.40) < 1e-4);
        NT_VERIFY(!proj->scalarsForGroup(30).valid);

        // CSR neighbors parity (<1e-6 precision) and top_k gate
        const auto neigh = proj->neighborsOfGroup(10, 10);
        NT_COMPARE(neigh.size(), std::size_t{2});
        NT_COMPARE(neigh[0].first, std::int64_t{20});
        NT_VERIFY(std::abs(neigh[0].second - 0.8) < 1e-6);
        NT_COMPARE(neigh[1].first, std::int64_t{30});
        NT_VERIFY(std::abs(neigh[1].second - 0.0) < 1e-6);
        NT_VERIFY(proj->neighborsOfGroup(10, 150).empty()); // exceeds top_k = 100

        // Rank query over float16 embeddings
        const auto ranked = proj->rankQuery(emb1, 3);
        NT_COMPARE(ranked.size(), std::size_t{3});
        NT_COMPARE(ranked[0].groupId, std::int64_t{10});
        NT_VERIFY(std::abs(ranked[0].score - 1.0F) < 1e-3F);
        NT_COMPARE(ranked[1].groupId, std::int64_t{20});
        NT_VERIFY(std::abs(ranked[1].score - 0.8F) < 1e-3F);
        NT_COMPARE(ranked[2].groupId, std::int64_t{30});
        NT_VERIFY(std::abs(ranked[2].score - 0.0F) < 1e-3F);

        // Verify FeatureStore::forSelectedFiles uses lazy lstat and catches disk overwrite!
        FeatureStore store(dbPathStd);
        NT_VERIFY(store.isOpen());
        const auto selected = store.forSelectedFiles({
            {fileAStd, *witA},
            {fileBStd, *witB},
            {fileCStd, *witC},
        });
        NT_VERIFY(selected && selected->isOpen());
        NT_COMPARE(selected->contentGroupForPath(fileAStd), std::int64_t{10});
        NT_COMPARE(selected->contentGroupForPath(fileBStd), std::int64_t{20});
        NT_VERIFY(selected->hasUsableEmbedding());

        // Overwrite fileC on disk -> a fresh selected view with stale captured witness rejects fileC lazily
        NT_VERIFY(createSampleAudioFile(fileC, 3075, 'Z'));
        const auto selectedAfterChange = store.forSelectedFiles({
            {fileAStd, *witA},
            {fileCStd, *witC},
        });
        NT_COMPARE(selectedAfterChange->contentGroupForPath(fileAStd), std::int64_t{10});
        NT_COMPARE(selectedAfterChange->contentGroupForPath(fileCStd), std::int64_t{-1});
    }

    void nativeStoreWithDeletedProvenanceIsNotBackfilled()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path dbPath = dir.filePath("native.sqlite");
        {
            auto db = muzaiten::native::SqliteDb::open(dbPath);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '5')").has_value());
            NT_VERIFY(db->exec("INSERT INTO meta VALUES('provenance_native', '1')").has_value());
            NT_VERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER, size INTEGER, status TEXT)").has_value());
            NT_VERIFY(db->exec("INSERT INTO files VALUES('/music/a.flac', 1, 10, 'ok')").has_value());
            NT_VERIFY(db->exec("CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)").has_value());
        }

        const std::string dbPathStd = dbPath.string();
        NT_VERIFY(!FeatureStoreProvenance::needsBackfill(dbPathStd));
        const auto res = FeatureStoreProvenance::backfill(dbPathStd, {});
        NT_VERIFY(!res.attempted);
        NT_VERIFY(res.skippedNative);
    }

    void halfReadStoreIsNotPublished()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string store = dir.filePathString("features.sqlite");
        const std::string index = dir.filePathString("features.idx");
        std::int64_t page = 0, pageSize = 0;
        {
            auto db = muzaiten::native::SqliteDb::open(store);
            NT_VERIFY(db.has_value());
            for (const char *sql : {
                     "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)",
                     "INSERT INTO meta VALUES('schema_version', '5')",
                     "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT)",
                     "INSERT INTO files VALUES('/music/a.flac', 1, 'ok')",
                     "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                     " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)",
                     "INSERT INTO semantic_generations VALUES(1, 'text-audio', 'model', 'sum', 'r1', 4, 1)",
                     "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER, vector BLOB)",
                     "INSERT INTO embeddings VALUES(1, 1, 4, X'0000803F000000000000000000000000')"}) {
                const auto done = db->exec(sql);
                NT_VERIFY2(done.has_value(), done ? "" : done.error());
            }
            auto root = db->prepare("SELECT rootpage, (SELECT page_size FROM pragma_page_size)"
                                    " FROM sqlite_schema WHERE name = 'embeddings'");
            NT_VERIFY(root.has_value());
            NT_VERIFY(root->step().value_or(false));
            page = root->columnInt64(0);
            pageSize = root->columnInt64(1);
        }
        std::string error;
        NT_VERIFY2(FeaturesProjection::build(store, index, false, &error), error);
        NT_VERIFY(std::filesystem::remove(index));

        auto bytes = nt::readFileBytes(store).value_or(std::vector<std::uint8_t>{});
        NT_VERIFY(page > 1 && bytes.size() >= static_cast<std::size_t>(page * pageSize));
        std::fill_n(bytes.begin() + (page - 1) * pageSize, pageSize, std::uint8_t{0xEE});
        NT_VERIFY(nt::writeFile(store, bytes));
        NT_VERIFY(!FeaturesProjection::build(store, index, false, &error));
        NT_VERIFY(!std::filesystem::exists(index));
    }

    void rankSemanticUsesMappedProjectionAndMatchesFallback()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path dbPath = dir.filePath("rank-semantic.sqlite");
        nt::ScopedEnv cacheEnv("XDG_CACHE_HOME", dir.filePathString("cache"));

        constexpr int kGroups = 20000;
        constexpr int kDim = 512;
        {
            auto db = muzaiten::native::SqliteDb::open(dbPath);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("PRAGMA synchronous = OFF").has_value());
            NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
            NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '5')").has_value());
            NT_VERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
            NT_VERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER, size INTEGER, content_group_id INTEGER, status TEXT)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE features(content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                " loudness_std_db REAL, spectral_centroid_mean_hz REAL, spectral_centroid_std_hz REAL,"
                " spectral_flatness_mean REAL, zero_crossing_rate REAL, onset_rate_hz REAL,"
                " energy REAL, extractor TEXT NOT NULL, version TEXT NOT NULL)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT NOT NULL,"
                " model TEXT NOT NULL, checkpoint_sha256 TEXT NOT NULL, feature_revision TEXT NOT NULL,"
                " vector_dim INTEGER NOT NULL, active INTEGER NOT NULL)").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE embeddings(content_group_id INTEGER NOT NULL, generation_id INTEGER NOT NULL,"
                " dim INTEGER NOT NULL, vector BLOB NOT NULL, PRIMARY KEY(content_group_id, generation_id))").has_value());
            NT_VERIFY(db->exec(
                "CREATE TABLE track_neighbors(content_group_id INTEGER NOT NULL, neighbor_group_id INTEGER NOT NULL,"
                " rank INTEGER NOT NULL, cosine REAL NOT NULL, generation_id INTEGER NOT NULL,"
                " algorithm_revision TEXT NOT NULL, top_k INTEGER NOT NULL,"
                " PRIMARY KEY(content_group_id, generation_id, rank))").has_value());
            NT_VERIFY(db->exec("INSERT INTO semantic_generations VALUES(1, 'audio-text', 'clap', 'sha', 'rev1', 512, 1)").has_value());

            NT_VERIFY(db->exec("BEGIN").has_value());
            auto insG = db->prepare("INSERT INTO content_groups VALUES(?)");
            auto insF = db->prepare("INSERT INTO files VALUES(?, 100, 200, ?, 'ok')");
            auto insE = db->prepare("INSERT INTO embeddings VALUES(?, 1, 512, ?)");
            NT_VERIFY(insG.has_value() && insF.has_value() && insE.has_value());
            std::mt19937 rng(42);
            std::normal_distribution<float> dist(0.0F, 1.0F);
            std::vector<float> vec(kDim);
            for (int g = 1; g <= kGroups; ++g) {
                insG->resetAndClear();
                insG->bind(1, g);
                NT_VERIFY(insG->exec().has_value());
                insF->resetAndClear();
                const std::string trackPath = "/music/g" + std::to_string(g) + ".flac";
                insF->bind(1, std::string_view(trackPath));
                insF->bind(2, g);
                NT_VERIFY(insF->exec().has_value());
                double n2 = 0.0;
                for (int d = 0; d < kDim; ++d) {
                    vec[static_cast<std::size_t>(d)] = (g == 777) ? (d == 0 ? 1.0F : 0.0F) : dist(rng);
                    n2 += static_cast<double>(vec[static_cast<std::size_t>(d)]) * vec[static_cast<std::size_t>(d)];
                }
                const float inv = static_cast<float>(1.0 / std::sqrt(n2));
                for (float &v : vec) v *= inv;
                insE->resetAndClear();
                insE->bind(1, g);
                const auto blob = encodeFloatVector(vec);
                insE->bindBlob(2, std::span<const std::uint8_t>(blob));
                NT_VERIFY(insE->exec().has_value());
            }
            insG->reset();
            insF->reset();
            insE->reset();
            NT_VERIFY(db->exec("COMMIT").has_value());
        }

        std::vector<float> query(kDim, 0.0F);
        query[0] = 1.0F;
        const std::string dbPathStd = dbPath.string();

        // 1. SQL fallback (no features.idx yet)
        std::size_t fbCount = 0;
        std::vector<FeatureStore::SemanticRankMatch> fbMatches;
        {
            FeatureStore store(dbPathStd);
            NT_VERIFY(store.isOpen());
            NT_VERIFY(store.mappedProjection() == nullptr);
            fbMatches = store.rankSemantic(query, 20, &fbCount);
            NT_COMPARE(fbCount, static_cast<std::size_t>(kGroups));
            NT_COMPARE(fbMatches.size(), std::size_t{20});
            NT_COMPARE(fbMatches.front().groupId, std::int64_t{777});
            NT_VERIFY(std::abs(fbMatches.front().score - 1.0) < 1e-4);
        }

        // 2. Build features.idx (unqualified) and verify mapped rankSemantic
        const std::string idxPath = FeaturesProjection::defaultIndexPath(
            dbPathStd, AppPaths::resolveProfile().cache);
        std::string buildErr;
        NT_VERIFY2(FeaturesProjection::build(dbPathStd, idxPath, /*qualifiedMode=*/false, &buildErr), buildErr);
        {
            FeatureStore store(dbPathStd);
            NT_VERIFY(store.isOpen());
            NT_VERIFY(store.mappedProjection() != nullptr);
            muzaiten::native::ElapsedTimer timer;
            timer.start();
            std::size_t mappedCount = 0;
            const auto mappedMatches = store.rankSemantic(query, 20, &mappedCount);
            const std::int64_t rankMs = timer.elapsedMs();
            NT_COMPARE(mappedCount, static_cast<std::size_t>(kGroups));
            NT_COMPARE(mappedMatches.size(), std::size_t{20});
            NT_COMPARE(mappedMatches.front().groupId, std::int64_t{777});
            NT_VERIFY(std::abs(mappedMatches.front().score - 1.0) < 1e-3);
            std::fprintf(stdout, "FeatureStore::rankSemantic (%d x %dd float16 mmap): %lld ms\n",
                kGroups, kDim, static_cast<long long>(rankMs));
            NT_VERIFY(rankMs < 100);
        }
        std::error_code rmEc;
        std::filesystem::remove(idxPath, rmEc);
    }
};

NT_MAIN(FeaturesProjectionTest)
