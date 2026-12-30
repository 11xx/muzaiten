#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "features/DspVersion.h"
#include "native/Crypto.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

class FeatureStoreTest final {
public:
    NT_SUITE(FeatureStoreTest)
        NT_CASE(absentFileIsClosed)
        NT_CASE(versionMismatchIsClosed)
        NT_CASE(versionTwoIsOpen)
        NT_CASE(versionThreeIsOpen)
        NT_CASE(versionFourIsOpen)
        NT_CASE(versionFiveReadsOnlyActiveGeneration)
        NT_CASE(groupLookupsRoundTrip)
        NT_CASE(batchLookupsAndScalarsRoundTrip)
        NT_CASE(statusCountsRows)
        NT_CASE(contentGroupIdsHonorMinimumSize)
        NT_CASE(versionOneEmbeddingReadsAreEmpty)
        NT_CASE(embeddingsAndNeighborsRoundTrip)
        NT_CASE(staleVersionRowsAreHiddenFromScalarReads)
        NT_CASE(untouchedOldStoreServesNoScalars)
        NT_CASE(openInspectedAndClosedHandleValidAndInvalidStores)
        NT_CASE(selectedGroupPathsRecoversBothRenamedCopies)
        NT_CASE(embeddingsRejectMixedLegacyModelsDualActiveGenerationsAndDimMismatch)
        NT_CASE(selectedEmbeddingsRequireProvenanceAndLiveWitness)
    NT_END_SUITE()

    void absentFileIsClosed();
    void versionMismatchIsClosed();
    void versionTwoIsOpen();
    void versionThreeIsOpen();
    void versionFourIsOpen();
    void versionFiveReadsOnlyActiveGeneration();
    void groupLookupsRoundTrip();
    void batchLookupsAndScalarsRoundTrip();
    void statusCountsRows();
    void contentGroupIdsHonorMinimumSize();
    void versionOneEmbeddingReadsAreEmpty();
    void embeddingsAndNeighborsRoundTrip();
    void staleVersionRowsAreHiddenFromScalarReads();
    void untouchedOldStoreServesNoScalars();
    void openInspectedAndClosedHandleValidAndInvalidStores();
    void selectedGroupPathsRecoversBothRenamedCopies();
    void embeddingsRejectMixedLegacyModelsDualActiveGenerationsAndDimMismatch();
    void selectedEmbeddingsRequireProvenanceAndLiveWitness();
};

namespace {

bool execSql(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = res.error() + ": " + std::string(sql);
    }
    return false;
}

std::vector<std::uint8_t> hexBytes(std::string_view hex)
{
    return muzaiten::native::fromHex(hex).value_or(std::vector<std::uint8_t>{});
}

bool createFixtureDatabase(const std::filesystem::path &path, int schemaVersion, std::string *error)
{
    auto opened = muzaiten::native::SqliteDb::open(path);
    if (!opened) {
        if (error != nullptr) *error = opened.error();
        return false;
    }
    auto &db = *opened;

    bool ok = true;
    ok = ok && execSql(db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", error);
    ok = ok && execSql(db,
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
    ok = ok && execSql(db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)", error);
    if (schemaVersion >= 3) {
        ok = ok && execSql(db,
                       "CREATE TABLE features("
                       " content_group_id INTEGER PRIMARY KEY,"
                       " tempo_bpm REAL,"
                       " loudness_lufs REAL,"
                       " loudness_std_db REAL,"
                       " spectral_centroid_mean_hz REAL,"
                       " spectral_centroid_std_hz REAL,"
                       " spectral_flatness_mean REAL,"
                       " zero_crossing_rate REAL,"
                       " onset_rate_hz REAL,"
                       " energy REAL,"
                       " extractor TEXT NOT NULL,"
                       " version TEXT NOT NULL)",
                       error);
    } else {
        ok = ok && execSql(db,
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
    }
    if (schemaVersion >= 5) {
        ok = ok && execSql(db,
                       "CREATE TABLE semantic_generations("
                       " id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
                       " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER,"
                       " active INTEGER)", error);
        ok = ok && execSql(db,
                       "CREATE TABLE embeddings("
                       " content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
                       " vector BLOB, PRIMARY KEY(content_group_id, generation_id))", error);
        ok = ok && execSql(db,
                       "CREATE TABLE track_neighbors("
                       " content_group_id INTEGER, neighbor_group_id INTEGER, rank INTEGER,"
                       " cosine REAL, generation_id INTEGER, algorithm_revision TEXT, top_k INTEGER,"
                       " PRIMARY KEY(content_group_id, generation_id, rank))", error);
        ok = ok && execSql(db,
                       "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-model',"
                       " 'fixture-sha', 'fixture-revision', 2, 1)", error);
    } else if (schemaVersion >= 2) {
        ok = ok && execSql(db,
                       "CREATE TABLE embeddings("
                       " content_group_id INTEGER PRIMARY KEY,"
                       " model TEXT NOT NULL,"
                       " version TEXT NOT NULL,"
                       " dim INTEGER NOT NULL,"
                       " vector BLOB NOT NULL)",
                       error);
        ok = ok && execSql(db,
                       "CREATE TABLE track_neighbors("
                       " content_group_id INTEGER NOT NULL,"
                       " neighbor_group_id INTEGER NOT NULL,"
                       " rank INTEGER NOT NULL,"
                       " cosine REAL NOT NULL,"
                       " PRIMARY KEY(content_group_id, rank))",
                       error);
    }

    if (ok) {
        auto meta = db.prepare("INSERT INTO meta(key, value) VALUES('schema_version', ?)");
        if (!meta) {
            if (error != nullptr) *error = meta.error();
            ok = false;
        } else {
            const std::string verStr = std::to_string(schemaVersion);
            meta->bind(1, std::string_view(verStr));
            if (auto res = meta->exec(); !res) {
                if (error != nullptr) *error = res.error();
                ok = false;
            }
        }
    }

    ok = ok && execSql(db, "INSERT INTO content_groups(id) VALUES(10)", error);
    ok = ok && execSql(db, "INSERT INTO content_groups(id) VALUES(11)", error);

    auto insertFile = [&](std::string_view filePath, std::int64_t mtime, std::int64_t size, std::int64_t durationMs,
                          std::string_view hash, const std::vector<std::uint8_t> &fingerprint,
                          std::optional<std::int64_t> groupId, std::string_view status) {
        if (!ok) return;
        auto insert = db.prepare(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
            "content_group_id, analyzed_at, status) VALUES(?, ?, ?, ?, ?, ?, ?, 1000, ?)");
        if (!insert) {
            if (error != nullptr) *error = insert.error();
            ok = false;
            return;
        }
        insert->bind(1, filePath);
        insert->bind(2, mtime);
        insert->bind(3, size);
        insert->bind(4, durationMs);
        insert->bind(5, hash);
        insert->bindBlob(6, std::span<const std::uint8_t>(fingerprint));
        if (groupId.has_value()) insert->bind(7, *groupId);
        else insert->bindNull(7);
        insert->bind(8, status);
        if (auto res = insert->exec(); !res) {
            if (error != nullptr) *error = res.error();
            ok = false;
        }
    };

    insertFile("/music/a.flac", 11, 100, 5000, "hash-a", hexBytes("01020304"), 10, "ok");
    insertFile("/music/a-copy.wav", 12, 120, 5000, "hash-a", hexBytes("01020304"), 10, "ok");
    insertFile("/music/b.flac", 13, 130, 7000, "hash-b", hexBytes("05060708"), 11, "ok");
    insertFile("/music/broken.flac", 14, 140, 0, "", {}, std::nullopt, "decode_failed");

    if (ok && schemaVersion >= 3) {
        for (const char *sql : {
            "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
            "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
            "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
            "VALUES(10, 120.5, -12.0, 1.5, 2300.0, 120.0, 0.2, 0.04, 2.0, 0.75, 'fixture', ?)",
            "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
            "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
            "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
            "VALUES(11, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 'fixture', ?)"}) {
            auto stmt = db.prepare(sql);
            if (!stmt) {
                if (error != nullptr) *error = stmt.error();
                ok = false;
                break;
            }
            stmt->bind(1, std::string_view(Dsp::kDspVersion));
            if (auto res = stmt->exec(); !res) {
                if (error != nullptr) *error = res.error();
                ok = false;
                break;
            }
        }
    }

    if (ok && schemaVersion < 3) {
        auto featureA = db.prepare(
            "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
            "brightness, extractor, version) VALUES(10, ?, 120.5, -12.0, 0.75, 0.6, 'fixture', ?)");
        auto featureB = db.prepare(
            "INSERT INTO features(content_group_id, bliss_vector, tempo_bpm, loudness, energy, "
            "brightness, extractor, version) VALUES(11, ?, NULL, NULL, NULL, NULL, 'fixture', ?)");
        if (!featureA || !featureB) {
            if (error != nullptr) *error = !featureA ? featureA.error() : featureB.error();
            ok = false;
        } else {
            const auto blobA = hexBytes("0000803f");
            const auto blobB = hexBytes("00000040");
            featureA->bindBlob(1, std::span<const std::uint8_t>(blobA));
            featureA->bind(2, std::string_view(Dsp::kDspVersion));
            featureB->bindBlob(1, std::span<const std::uint8_t>(blobB));
            featureB->bind(2, std::string_view(Dsp::kDspVersion));
            if (auto r1 = featureA->exec(); !r1) {
                if (error != nullptr) *error = r1.error();
                ok = false;
            } else if (auto r2 = featureB->exec(); !r2) {
                if (error != nullptr) *error = r2.error();
                ok = false;
            }
        }
    }

    if (ok && schemaVersion >= 5) {
        auto embA = db.prepare("INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(10, 1, 2, ?)");
        auto embB = db.prepare("INSERT INTO embeddings(content_group_id, generation_id, dim, vector) VALUES(11, 1, 2, ?)");
        ok = embA.has_value() && embB.has_value();
        if (ok) {
            const auto vA = hexBytes("0000803f00000000");
            const auto vB = hexBytes("000000000000803f");
            embA->bindBlob(1, std::span<const std::uint8_t>(vA));
            embB->bindBlob(1, std::span<const std::uint8_t>(vB));
            ok = embA->exec().has_value() && embB->exec().has_value();
        }
    } else if (ok && schemaVersion >= 2) {
        auto embA = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(10, 'fixture-model', 'fixture-version', 2, ?)");
        auto embB = db.prepare(
            "INSERT INTO embeddings(content_group_id, model, version, dim, vector) "
            "VALUES(11, 'fixture-model', 'fixture-version', 2, ?)");
        if (!embA || !embB) {
            if (error != nullptr) *error = !embA ? embA.error() : embB.error();
            ok = false;
        } else {
            const auto vA = hexBytes("0000803f00000000");
            const auto vB = hexBytes("000000000000803f");
            embA->bindBlob(1, std::span<const std::uint8_t>(vA));
            embB->bindBlob(1, std::span<const std::uint8_t>(vB));
            if (auto r1 = embA->exec(); !r1) {
                if (error != nullptr) *error = r1.error();
                ok = false;
            } else if (auto r2 = embB->exec(); !r2) {
                if (error != nullptr) *error = r2.error();
                ok = false;
            }
        }
    }
    if (ok && schemaVersion >= 5) {
        ok = ok && execSql(db, "INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 100)", error);
        ok = ok && execSql(db, "INSERT INTO track_neighbors VALUES(11, 10, 1, 0.5, 1, 'cosine-blockwise-v1', 100)", error);
    } else if (ok && schemaVersion >= 2) {
        ok = ok && execSql(db,
                       "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                       "VALUES(10, 11, 1, 0.5)",
                       error);
        ok = ok && execSql(db,
                       "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
                       "VALUES(11, 10, 1, 0.5)",
                       error);
    }

    return ok;
}

std::string createFixture(nt::TempDir &temp, int schemaVersion, std::string *error)
{
    const std::filesystem::path path = temp.filePath("features.sqlite");
    if (!createFixtureDatabase(path, schemaVersion, error)) {
        return {};
    }
    return path.string();
}

bool setFixtureVersions(const std::string &path,
    const std::unordered_map<std::int64_t, std::string> &rowVersions,
    const std::optional<std::string> &storeVersion, std::string *error)
{
    auto opened = muzaiten::native::SqliteDb::open(path);
    if (!opened) {
        if (error != nullptr) *error = opened.error();
        return false;
    }
    auto &db = *opened;

    auto update = db.prepare("UPDATE features SET version = ? WHERE content_group_id = ?");
    if (!update) {
        if (error != nullptr) *error = update.error();
        return false;
    }
    for (const auto &[gid, ver] : rowVersions) {
        update->resetAndClear();
        update->bind(1, std::string_view(ver));
        update->bind(2, gid);
        if (auto res = update->exec(); !res) {
            if (error != nullptr) *error = res.error();
            return false;
        }
    }

    if (storeVersion.has_value()) {
        auto meta = db.prepare(
            "INSERT INTO meta(key, value) VALUES('dsp_version', ?) "
            "ON CONFLICT(key) DO UPDATE SET value = excluded.value");
        if (!meta) {
            if (error != nullptr) *error = meta.error();
            return false;
        }
        meta->bind(1, std::string_view(*storeVersion));
        if (auto res = meta->exec(); !res) {
            if (error != nullptr) *error = res.error();
            return false;
        }
    }
    return true;
}

} // namespace

void FeatureStoreTest::absentFileIsClosed()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    FeatureStore store(temp.filePathString("missing.sqlite"));
    NT_VERIFY(!store.isOpen());
    NT_COMPARE(store.schemaVersion(), -1);
    NT_COMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t{-1});
    NT_VERIFY(store.contentGroupsForPaths({"/music/a.flac"}).empty());
    NT_VERIFY(store.pathsInGroup(10).empty());
    NT_VERIFY(!store.scalarsForGroup(10).valid);
    NT_VERIFY(store.scalarsForGroups({10}).empty());

    const FeatureStore::Status status = store.status();
    NT_COMPARE(status.files, std::int64_t{0});
    NT_COMPARE(status.ok, std::int64_t{0});
    NT_COMPARE(status.failed, std::int64_t{0});
    NT_COMPARE(status.groups, std::int64_t{0});
    NT_COMPARE(status.featured, std::int64_t{0});
    NT_COMPARE(status.featuredFresh, std::int64_t{0});
    NT_COMPARE(status.featuredStale, std::int64_t{0});
    NT_VERIFY(status.dspVersion.empty());
    NT_VERIFY(status.expectedDspVersion.empty());
}

void FeatureStoreTest::versionMismatchIsClosed()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 6, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(!store.isOpen());
    NT_COMPARE(store.schemaVersion(), -1);
    NT_COMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t{-1});
}

void FeatureStoreTest::versionFourIsOpen()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    // A v4 store is a v3 store plus the indexer-private file_features table;
    // the fixture does not need that table for the app read path to work.
    std::string error;
    const std::string path = createFixture(temp, 4, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_COMPARE(store.schemaVersion(), 4);
    NT_VERIFY(store.scalarsForGroup(10).valid);
}

void FeatureStoreTest::versionFiveReadsOnlyActiveGeneration()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 5, &error);
    NT_VERIFY2(!path.empty(), error);
    {
        auto db = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec(
            "INSERT INTO semantic_generations VALUES(2, 'clap', 'new-model', 'new-sha', 'new-revision', 2, 0)").has_value());
        NT_VERIFY(db->exec(
            "INSERT INTO embeddings VALUES(10, 2, 2, x'000000000000803f')").has_value());
    }
    {
        FeatureStore store(path);
        NT_VERIFY(store.isOpen());
        NT_COMPARE(store.schemaVersion(), 5);
        const auto emb10 = store.embeddingForGroup(10);
        NT_COMPARE(emb10.at(0), 1.0F);
        NT_COMPARE(store.neighborsOfGroup(10, 1).size(), std::size_t{1});
        const auto generation = store.activeSemanticGeneration();
        NT_VERIFY(generation.valid());
        NT_COMPARE(generation.model, std::string("fixture-model"));
    }
    {
        auto db = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("UPDATE semantic_generations SET active = (id = 2)").has_value());
    }
    FeatureStore partial(path);
    const auto emb10 = partial.embeddingForGroup(10);
    NT_COMPARE(emb10.at(1), 1.0F);
    NT_VERIFY(partial.embeddingForGroup(11).empty());
    NT_VERIFY(partial.neighborsOfGroup(10, 1).empty());
    const auto activeGen = partial.activeSemanticGeneration();
    NT_COMPARE(activeGen.featureRevision, std::string("new-revision"));
}

void FeatureStoreTest::versionTwoIsOpen()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 2, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_COMPARE(store.schemaVersion(), 2);
    NT_COMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t{10});
    NT_VERIFY(store.scalarsForGroup(10).valid);
}

void FeatureStoreTest::versionThreeIsOpen()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 3, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_COMPARE(store.schemaVersion(), 3);
    NT_COMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t{10});

    const FeatureStore::Scalars groupA = store.scalarsForGroup(10);
    NT_VERIFY(groupA.valid);
    NT_COMPARE(groupA.tempoBpm, 120.5);
    NT_COMPARE(groupA.loudness, -12.0);
    NT_COMPARE(groupA.energy, 0.75);
    NT_COMPARE(groupA.brightness, 2300.0);
}

void FeatureStoreTest::groupLookupsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 1, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_COMPARE(store.schemaVersion(), 1);
    NT_COMPARE(store.contentGroupForPath("/music/a.flac"), std::int64_t{10});
    NT_COMPARE(store.contentGroupForPath("/music/a-copy.wav"), std::int64_t{10});
    NT_COMPARE(store.contentGroupForPath("/music/b.flac"), std::int64_t{11});
    NT_COMPARE(store.contentGroupForPath("/music/broken.flac"), std::int64_t{-1});
    NT_COMPARE(store.contentGroupForPath("/music/missing.flac"), std::int64_t{-1});

    const std::vector<std::string> paths = store.pathsInGroup(10);
    NT_COMPARE(paths.size(), std::size_t{2});
    NT_VERIFY(std::find(paths.begin(), paths.end(), std::string("/music/a-copy.wav")) != paths.end());
    NT_VERIFY(std::find(paths.begin(), paths.end(), std::string("/music/a.flac")) != paths.end());
    NT_VERIFY(store.pathsInGroup(999).empty());
}

void FeatureStoreTest::batchLookupsAndScalarsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 1, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    const std::unordered_map<std::string, std::int64_t> groups = store.contentGroupsForPaths({
        "/music/a.flac",
        "/music/b.flac",
        "/music/missing.flac",
    });
    NT_COMPARE(groups.size(), std::size_t{2});
    NT_COMPARE(groups.at("/music/a.flac"), std::int64_t{10});
    NT_COMPARE(groups.at("/music/b.flac"), std::int64_t{11});

    const FeatureStore::Scalars groupA = store.scalarsForGroup(10);
    NT_VERIFY(groupA.valid);
    NT_COMPARE(groupA.tempoBpm, 120.5);
    NT_COMPARE(groupA.loudness, -12.0);
    NT_COMPARE(groupA.energy, 0.75);
    NT_COMPARE(groupA.brightness, 0.6);

    const FeatureStore::Scalars groupB = store.scalarsForGroup(11);
    NT_VERIFY(groupB.valid);
    NT_COMPARE(groupB.tempoBpm, -1.0);
    NT_COMPARE(groupB.loudness, 0.0);
    NT_COMPARE(groupB.energy, -1.0);
    NT_COMPARE(groupB.brightness, -1.0);
    NT_VERIFY(!store.scalarsForGroup(999).valid);

    const std::unordered_map<std::int64_t, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11, 999});
    NT_COMPARE(many.size(), std::size_t{2});
    NT_VERIFY(many.at(10).valid);
    NT_COMPARE(many.at(10).tempoBpm, 120.5);
    NT_VERIFY(many.at(11).valid);
    NT_COMPARE(many.at(11).energy, -1.0);
}

void FeatureStoreTest::statusCountsRows()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 1, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    const FeatureStore::Status status = store.status();
    NT_COMPARE(status.files, std::int64_t{4});
    NT_COMPARE(status.ok, std::int64_t{3});
    NT_COMPARE(status.failed, std::int64_t{1});
    NT_COMPARE(status.groups, std::int64_t{2});
    NT_COMPARE(status.featured, std::int64_t{2});
    NT_COMPARE(status.featuredFresh, std::int64_t{2});
    NT_COMPARE(status.featuredStale, std::int64_t{0});
    // Missing store metadata is diagnostic only. Per-row version is the
    // authority, so current rows remain safe to serve.
    NT_VERIFY(status.dspVersion.empty());
    NT_COMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
}

void FeatureStoreTest::contentGroupIdsHonorMinimumSize()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 1, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);

    NT_COMPARE(store.contentGroupIds(1), std::vector<std::int64_t>({10, 11}));
    NT_COMPARE(store.contentGroupIds(2), std::vector<std::int64_t>({10}));
    NT_VERIFY(store.contentGroupIds(3).empty());
}

void FeatureStoreTest::versionOneEmbeddingReadsAreEmpty()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 1, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.embeddingForGroup(10).empty());
    NT_VERIFY(store.embeddingsForGroups({10, 11}).empty());
    NT_VERIFY(store.neighborsOfGroup(10, 10).empty());
}

void FeatureStoreTest::embeddingsAndNeighborsRoundTrip()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 2, &error);
    NT_VERIFY2(!path.empty(), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());

    const std::vector<float> groupA = store.embeddingForGroup(10);
    NT_COMPARE(groupA.size(), std::size_t{2});
    NT_COMPARE(groupA.at(0), 1.0F);
    NT_COMPARE(groupA.at(1), 0.0F);
    NT_VERIFY(store.embeddingForGroup(999).empty());

    const std::unordered_map<std::int64_t, std::vector<float>> embeddings = store.embeddingsForGroups({10, 11, 999});
    NT_COMPARE(embeddings.size(), std::size_t{2});
    NT_COMPARE(embeddings.at(11).size(), std::size_t{2});
    NT_COMPARE(embeddings.at(11).at(0), 0.0F);
    NT_COMPARE(embeddings.at(11).at(1), 1.0F);

    const std::vector<std::pair<std::int64_t, double>> neighbors = store.neighborsOfGroup(10, 10);
    NT_COMPARE(neighbors.size(), std::size_t{1});
    NT_COMPARE(neighbors.front().first, std::int64_t{11});
    NT_COMPARE(neighbors.front().second, 0.5);
    NT_VERIFY(store.neighborsOfGroup(10, 0).empty());
    NT_VERIFY(store.neighborsOfGroup(999, 10).empty());
}

void FeatureStoreTest::staleVersionRowsAreHiddenFromScalarReads()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 3, &error);
    NT_VERIFY2(!path.empty(), error);
    NT_VERIFY2(setFixtureVersions(path,
                   {{10, "muzaiten-dsp-old"}},
                   std::string(Dsp::kDspVersion),
                   &error),
        error);

    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(!store.scalarsForGroup(10).valid);
    NT_VERIFY(store.scalarsForGroup(11).valid);

    const std::unordered_map<std::int64_t, FeatureStore::Scalars> many = store.scalarsForGroups({10, 11});
    NT_COMPARE(many.size(), std::size_t{1});
    NT_VERIFY(!many.contains(10));
    NT_VERIFY(many.at(11).valid);

    const FeatureStore::Status status = store.status();
    NT_COMPARE(status.featured, std::int64_t{2});
    NT_COMPARE(status.featuredFresh, std::int64_t{1});
    NT_COMPARE(status.featuredStale, std::int64_t{1});
    NT_COMPARE(status.dspVersion, std::string(Dsp::kDspVersion));
    NT_COMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
}

void FeatureStoreTest::untouchedOldStoreServesNoScalars()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    std::string error;
    const std::string path = createFixture(temp, 3, &error);
    NT_VERIFY2(!path.empty(), error);
    const std::unordered_map<std::int64_t, std::string> oldRows{
        {10, "muzaiten-dsp-old"},
        {11, "muzaiten-dsp-old"},
    };

    // An empty or missing meta value is reported as unknown, but never makes
    // old per-row versions current. This covers old/partially initialized
    // stores without relying on an indexer open to stamp metadata first.
    NT_VERIFY2(setFixtureVersions(path, oldRows, std::string{}, &error), error);
    {
        FeatureStore store(path);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(!store.scalarsForGroup(10).valid);
        NT_VERIFY(store.scalarsForGroups({10, 11}).empty());
        const FeatureStore::Status status = store.status();
        NT_VERIFY(status.dspVersion.empty());
        NT_COMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
        NT_COMPARE(status.featured, std::int64_t{2});
        NT_COMPARE(status.featuredFresh, std::int64_t{0});
        NT_COMPARE(status.featuredStale, std::int64_t{2});
    }

    NT_VERIFY2(setFixtureVersions(path, {}, std::string("muzaiten-dsp-old"), &error), error);
    FeatureStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(!store.scalarsForGroup(10).valid);
    NT_VERIFY(store.scalarsForGroups({10, 11}).empty());
    const FeatureStore::Status status = store.status();
    NT_COMPARE(status.dspVersion, std::string("muzaiten-dsp-old"));
    NT_COMPARE(status.expectedDspVersion, std::string(Dsp::kDspVersion));
    NT_COMPARE(status.featured, std::int64_t{2});
    NT_COMPARE(status.featuredFresh, std::int64_t{0});
    NT_COMPARE(status.featuredStale, std::int64_t{2});
}

void FeatureStoreTest::openInspectedAndClosedHandleValidAndInvalidStores()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    auto closedStore = FeatureStore::closed();
    NT_VERIFY(closedStore != nullptr);
    NT_VERIFY(!closedStore->isOpen());
    NT_COMPARE(closedStore->schemaVersion(), -1);

    std::string error;
    const std::string validPath = createFixture(temp, FeatureStore::maximumSchemaVersion, &error);
    NT_VERIFY2(!validPath.empty(), error);

    std::string inspectError;
    auto opened = FeatureStore::openInspected(validPath, &inspectError);
    NT_VERIFY2(inspectError.empty(), inspectError);
    NT_VERIFY(opened != nullptr);
    NT_VERIFY(opened->isOpen());
    NT_COMPARE(opened->schemaVersion(), FeatureStore::maximumSchemaVersion);
    NT_COMPARE(opened->contentGroupForPath("/music/a.flac"), std::int64_t{10});

    const std::filesystem::path corruptPath = temp.filePath("corrupt.sqlite");
    NT_VERIFY(nt::writeFile(corruptPath, "not a sqlite database"));
    inspectError.clear();
    auto badStore = FeatureStore::openInspected(corruptPath.string(), &inspectError);
    NT_VERIFY(badStore != nullptr);
    NT_VERIFY(!badStore->isOpen());
    NT_VERIFY(!inspectError.empty());

    const std::filesystem::path futurePath = temp.filePath("future.sqlite");
    NT_VERIFY2(createFixtureDatabase(futurePath, FeatureStore::maximumSchemaVersion + 1, &error), error);
    inspectError.clear();
    auto futureStore = FeatureStore::openInspected(futurePath.string(), &inspectError);
    NT_VERIFY(futureStore != nullptr);
    NT_VERIFY(!futureStore->isOpen());
    NT_VERIFY2(inspectError.find("Unsupported schema version") != std::string::npos, inspectError);
}

void FeatureStoreTest::selectedGroupPathsRecoversBothRenamedCopies()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    const std::filesystem::path origA = temp.filePath("orig-a.bin");
    const std::filesystem::path origB = temp.filePath("orig-b.bin");
    const std::filesystem::path unrelated = temp.filePath("unrelated.bin");
    const std::string sharedBytes = "identical-audio-copy-payload-0123456789";
    for (const std::filesystem::path &path : {origA, origB}) {
        NT_VERIFY(nt::writeFile(path, sharedBytes));
    }
    NT_VERIFY(nt::writeFile(unrelated, "different-audio-payload"));

    const auto witnessOrigA = AnalysisSource::observe(origA.string());
    const auto witnessOrigB = AnalysisSource::observe(origB.string());
    NT_VERIFY(witnessOrigA && witnessOrigB);
    std::int64_t budget = AnalysisSource::maxFileBytes;
    const std::string contentKeyA = AnalysisSource::contentKey(origA.string(), *witnessOrigA, budget);
    const std::string contentKeyB = AnalysisSource::contentKey(origB.string(), *witnessOrigB, budget);
    NT_VERIFY(!contentKeyA.empty());
    NT_COMPARE(contentKeyA, contentKeyB);

    const std::filesystem::path dbPath = temp.filePath("renamed-group.sqlite");
    {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO meta VALUES('schema_version', '5')", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')",
            &error), error);
        NT_VERIFY2(execSql(*db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(42)", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE analysis_file_sources("
            " path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)",
            &error), error);
        auto insertFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, 42)");
        NT_VERIFY(insertFile.has_value());
        auto insertSource = db->prepare(
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
            "VALUES(?, ?, ?, NULL)");
        NT_VERIFY(insertSource.has_value());
        for (const auto &[path, witness, key] : {
                 std::tuple{origA.string(), *witnessOrigA, contentKeyA},
                 std::tuple{origB.string(), *witnessOrigB, contentKeyB}}) {
            insertFile->resetAndClear();
            insertFile->bind(1, std::string_view(path));
            NT_VERIFY(insertFile->exec().has_value());
            insertSource->resetAndClear();
            insertSource->bind(1, std::string_view(path));
            insertSource->bind(2, AnalysisSource::version(witness));
            insertSource->bind(3, std::string_view(key));
            NT_VERIFY(insertSource->exec().has_value());
        }
    }

    // Rename both analyzed copies before analysis refreshes.
    const std::filesystem::path renamedA = temp.filePath("renamed-a.bin");
    const std::filesystem::path renamedB = temp.filePath("renamed-b.bin");
    std::error_code ec;
    std::filesystem::rename(origA, renamedA, ec);
    NT_VERIFY(!ec);
    std::filesystem::rename(origB, renamedB, ec);
    NT_VERIFY(!ec);
    const std::string renamedAStd = renamedA.string();
    const std::string renamedBStd = renamedB.string();
    const std::string unrelatedStd = unrelated.string();
    const auto witnessRenamedA = AnalysisSource::observe(renamedAStd);
    const auto witnessRenamedB = AnalysisSource::observe(renamedBStd);
    const auto witnessUnrelated = AnalysisSource::observe(unrelatedStd);
    NT_VERIFY(witnessRenamedA && witnessRenamedB && witnessUnrelated);

    FeatureStore store(dbPath.string());
    NT_VERIFY(store.isOpen());

    const auto selectedView = store.forSelectedFiles({
        {renamedAStd, *witnessRenamedA},
        {renamedBStd, *witnessRenamedB},
        {unrelatedStd, *witnessUnrelated},
    });
    NT_VERIFY(selectedView && selectedView->isOpen());
    const auto workerPeers = selectedView->selectedGroupPeers();
    NT_COMPARE(workerPeers.at(42), std::vector<std::string>({renamedAStd, renamedBStd}));

    std::unordered_map<std::string, ScanReadWitness> witnesses{
        {renamedAStd, *witnessRenamedA},
        {renamedBStd, *witnessRenamedB},
        {unrelatedStd, *witnessUnrelated},
    };
    std::vector<std::string> observedKeys;
    const std::vector<std::string> resolved = store.selectedGroupPathsForFile(
        {renamedAStd, *witnessRenamedA},
        [&](const std::string &path) -> std::optional<ScanReadWitness> {
            const auto it = witnesses.find(path);
            return it == witnesses.end() ? std::nullopt : std::optional<ScanReadWitness>(it->second);
        },
        [&](std::int64_t groupId, const std::vector<std::string> &contentKeys) {
            observedKeys = contentKeys;
            std::vector<std::string> extra;
            if (auto it = workerPeers.find(groupId); it != workerPeers.end()) {
                extra = it->second;
            }
            extra.push_back(unrelatedStd);
            return extra;
        });
    NT_COMPARE(observedKeys, std::vector<std::string>({contentKeyA}));
    NT_COMPARE(resolved, std::vector<std::string>({renamedAStd, renamedBStd}));
}

void FeatureStoreTest::embeddingsRejectMixedLegacyModelsDualActiveGenerationsAndDimMismatch()
{
    // 1. Schema v5 with mismatched row dim ignores the bad row; dual active
    //    generations are rejected as mixed incompatible.
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        std::string error;
        const std::string path = createFixture(temp, 5, &error);
        NT_VERIFY2(!path.empty(), error);

        {
            auto db = muzaiten::native::SqliteDb::open(path);
            NT_VERIFY(db.has_value());
            // Group 11 gets a 3-float vector while generation 1 declares vector_dim = 2.
            NT_VERIFY(db->exec(
                "UPDATE embeddings SET dim = 3, vector = x'0000803f0000000000000000'"
                " WHERE content_group_id = 11 AND generation_id = 1").has_value());
        }

        {
            FeatureStore store(path);
            NT_VERIFY(store.isOpen());
            const auto embs = store.embeddingsForGroups({10, 11});
            NT_COMPARE(embs.size(), std::size_t{1});
            NT_VERIFY(embs.contains(10));
            NT_VERIFY(!embs.contains(11));
            NT_VERIFY(store.embeddingForGroup(11).empty());
        }

        // Activate a second generation simultaneously -> mixed active generations -> empty fallback.
        {
            auto db = muzaiten::native::SqliteDb::open(path);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec(
                "INSERT INTO semantic_generations VALUES(2, 'clap', 'other-model', 'other-sha', 'rev2', 2, 1)").has_value());
        }

        {
            FeatureStore store(path);
            NT_VERIFY(store.isOpen());
            NT_VERIFY(!store.activeSemanticGeneration().valid());
            NT_VERIFY(store.embeddingsForGroups({10, 11}).empty());
            NT_VERIFY(store.embeddingForGroup(10).empty());
        }
    }

    // 2. Schema v3 legacy store with mixed (model, version) rows refuses to mix them.
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        std::string error;
        const std::string path = createFixture(temp, 3, &error);
        NT_VERIFY2(!path.empty(), error);

        {
            auto db = muzaiten::native::SqliteDb::open(path);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec(
                "UPDATE embeddings SET model = 'other-model', version = 'v2' WHERE content_group_id = 11").has_value());
        }

        FeatureStore store(path);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.embeddingsForGroups({10, 11}).empty());
    }
}

void FeatureStoreTest::selectedEmbeddingsRequireProvenanceAndLiveWitness()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    const std::filesystem::path fileA = temp.filePath("qualified-a.flac");
    const std::filesystem::path fileB = temp.filePath("unprovenanced-b.flac");
    const std::string fileAStd = fileA.string();
    const std::string fileBStd = fileB.string();
    NT_VERIFY(nt::writeFile(fileA, "qualified-audio-a"));
    NT_VERIFY(nt::writeFile(fileB, "unprovenanced-audio-b"));
    const auto witA = AnalysisSource::observe(fileAStd);
    const auto witB = AnalysisSource::observe(fileBStd);
    NT_VERIFY(witA && witB);

    const std::filesystem::path dbPath = temp.filePath("qualified-embs.sqlite");
    {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(db.has_value());
        std::string error;
        NT_VERIFY2(execSql(*db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO meta VALUES('schema_version', '5')", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')",
            &error), error);
        NT_VERIFY2(execSql(*db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(10)", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO content_groups VALUES(11)", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT,"
            " checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)",
            &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER,"
            " vector BLOB, PRIMARY KEY(content_group_id, generation_id))", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL,"
            " content_key TEXT, scalar_version TEXT)", &error), error);
        NT_VERIFY2(execSql(*db,
            "CREATE TABLE analysis_embedding_sources(content_group_id INTEGER, generation_id INTEGER,"
            " path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT,"
            " PRIMARY KEY(content_group_id, generation_id))", &error), error);

        const std::string sha(64, 'c');
        {
            auto q = db->prepare(
                "INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture-clap', ?, 'rev1', 2, 1)");
            NT_VERIFY(q.has_value());
            q->bind(1, std::string_view(sha));
            NT_VERIFY(q->exec().has_value());
        }

        auto insFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, ?)");
        NT_VERIFY(insFile.has_value());
        auto insSrc = db->prepare(
            "INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) "
            "VALUES(?, ?, '', NULL)");
        NT_VERIFY(insSrc.has_value());
        for (const auto &[p, g, w] : {
                 std::tuple{fileAStd, 10, *witA},
                 std::tuple{fileBStd, 11, *witB}}) {
            insFile->resetAndClear();
            insFile->bind(1, std::string_view(p));
            insFile->bind(2, g);
            NT_VERIFY(insFile->exec().has_value());
            insSrc->resetAndClear();
            insSrc->bind(1, std::string_view(p));
            insSrc->bind(2, AnalysisSource::version(w));
            NT_VERIFY(insSrc->exec().has_value());
        }

        // Both groups have embeddings in SQLite, but only group 10 carries valid provenance;
        // empty content_key must not falsely qualify a mismatched entry.
        NT_VERIFY2(execSql(*db, "INSERT INTO embeddings VALUES(10, 1, 2, x'0000803f00000000')", &error), error);
        NT_VERIFY2(execSql(*db, "INSERT INTO embeddings VALUES(11, 1, 2, x'000000000000803f')", &error), error);

        auto insEmbSrc = db->prepare(
            "INSERT INTO analysis_embedding_sources(content_group_id, generation_id, path, file_version, content_key) "
            "VALUES(?, 1, ?, ?, '')");
        NT_VERIFY(insEmbSrc.has_value());
        insEmbSrc->bind(1, 10);
        insEmbSrc->bind(2, std::string_view(fileAStd));
        insEmbSrc->bind(3, AnalysisSource::version(*witA));
        NT_VERIFY(insEmbSrc->exec().has_value());
        // Group 11 provenance has stale file_version and empty content_key -> must not match empty content_key.
        insEmbSrc->resetAndClear();
        insEmbSrc->bind(1, 11);
        insEmbSrc->bind(2, std::string_view(fileBStd));
        insEmbSrc->bind(3, std::string_view("stale-version"));
        NT_VERIFY(insEmbSrc->exec().has_value());
    }

    FeatureStore store(dbPath.string());
    NT_VERIFY(store.isOpen());
    const auto selected = store.forSelectedFiles({{fileAStd, *witA}, {fileBStd, *witB}});
    NT_VERIFY(selected && selected->isOpen());
    const auto embs = selected->embeddingsForGroups({10, 11});
    NT_COMPARE(embs.size(), std::size_t{1});
    NT_VERIFY(embs.contains(10));
    NT_VERIFY(!embs.contains(11));

    // Mutate fileA on disk -> stale live witness rejects group 10 as well.
    NT_VERIFY(nt::writeFile(fileA, "modified-audio-a-changed-size"));
    const auto staleSelected = store.forSelectedFiles({{fileAStd, *witA}, {fileBStd, *witB}});
    NT_VERIFY(staleSelected && staleSelected->isOpen());
    NT_VERIFY(staleSelected->embeddingsForGroups({10, 11}).empty());
}

NT_MAIN(FeatureStoreTest)
