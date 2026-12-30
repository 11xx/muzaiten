#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "features/AudioAnalysisData.h"
#include "features/FeatureStore.h"
#include "indexer/DspVersion.h"
#include "native/SqliteDb.h"
#include "reco/GenreCuration.h"

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

class CurationDialogDataTest final {
public:
    NT_SUITE(CurationDialogDataTest)
        NT_CASE(aliasValidationFoldsAndRejectsSelf)
        NT_CASE(genreReportRowsMarkAliasAndIgnoredGenres)
        NT_CASE(genreReportComparesLettersOfEveryScript)
        NT_CASE(statusSummaryIncludesEmbeddingCoverage)
        NT_CASE(audioAnalysisProgressLabelsAreHumanReadable)
        NT_CASE(duplicateGroupsRankCopiesAndRespectPins)
    NT_END_SUITE()

    void aliasValidationFoldsAndRejectsSelf();
    void genreReportRowsMarkAliasAndIgnoredGenres();
    void genreReportComparesLettersOfEveryScript();
    void statusSummaryIncludesEmbeddingCoverage();
    void audioAnalysisProgressLabelsAreHumanReadable();
    void duplicateGroupsRankCopiesAndRespectPins();
};

namespace {

Track makeTrack(const std::string &path, const std::string &title, const std::string &artist,
    const std::string &genre = {}, const std::string &codec = {},
    int bitDepth = 0, int sampleRateHz = 0, int bitrateKbps = 0)
{
    const std::filesystem::path fsPath(path);
    Track track;
    track.path = path;
    track.parentDir = fsPath.parent_path().string();
    track.filename = fsPath.filename().string();
    track.title = title;
    track.artistName = artist;
    track.albumArtistName = artist;
    track.albumTitle = "Album";
    track.durationMs = 240000;
    track.fileSize = 1024;
    track.fileMtime = 1234;
    track.codec = codec;
    track.bitDepth = bitDepth;
    track.sampleRateHz = sampleRateHz;
    track.bitrateKbps = bitrateKbps;
    if (!genre.empty()) {
        MetadataBlob::FullMetadata metadata;
        metadata.tags.emplace("GENRE", std::vector<std::string>{genre});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(metadata);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    return track;
}

bool execSql(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = res.error() + ": " + std::string(sql);
    }
    return false;
}

void createFeatureDb(const std::filesystem::path &path,
    const std::vector<std::pair<std::string, std::int64_t>> &files,
    bool withEmbeddings = false)
{
    auto opened = muzaiten::native::SqliteDb::open(path);
    NT_VERIFY(opened.has_value());
    auto &db = *opened;
    std::string error;
    NT_VERIFY2(execSql(db, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", &error), error);
    NT_VERIFY2(execSql(db,
                   "INSERT INTO meta(key, value) VALUES"
                   "('schema_version', '3'),"
                   "('dsp_version', 'muzaiten-dsp-test'),"
                   "('last_scan_finished_at', '1767225600'),"
                   "('last_scan_elapsed_secs', '2530.0'),"
                   "('last_scan_scanned', '12'),"
                   "('last_scan_skipped', '3'),"
                   "('last_scan_failed', '1'),"
                   "('last_scan_mean_ms_per_track', '1200.5'),"
                   "('last_scan_power', 'background')",
                   &error),
        error);
    NT_VERIFY2(execSql(db,
                   "CREATE TABLE files("
                   " path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                   " duration_ms INTEGER, decode_hash TEXT, chromaprint_fp BLOB,"
                   " content_group_id INTEGER, analyzed_at INTEGER NOT NULL,"
                   " status TEXT NOT NULL DEFAULT 'ok')",
                   &error),
        error);
    NT_VERIFY2(execSql(db, "CREATE TABLE content_groups(id INTEGER PRIMARY KEY)", &error), error);
    NT_VERIFY2(execSql(db,
                   "CREATE TABLE features("
                   " content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                   " loudness_std_db REAL, spectral_centroid_mean_hz REAL,"
                   " spectral_centroid_std_hz REAL, spectral_flatness_mean REAL,"
                   " zero_crossing_rate REAL, onset_rate_hz REAL, energy REAL,"
                   " extractor TEXT NOT NULL, version TEXT NOT NULL)",
                   &error),
        error);
    std::set<std::int64_t> insertedGroups;
    for (const auto &file : files) {
        if (!insertedGroups.contains(file.second)) {
            auto group = db.prepare("INSERT INTO content_groups(id) VALUES(?)");
            NT_VERIFY(group.has_value());
            group->bind(1, file.second);
            auto res = group->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
            insertedGroups.insert(file.second);
        }
        auto insert = db.prepare(
            "INSERT INTO files(path, mtime, size, content_group_id, analyzed_at, status)"
            " VALUES(?, 1, 1024, ?, 100, 'ok')");
        NT_VERIFY(insert.has_value());
        insert->bind(1, std::string_view(file.first));
        insert->bind(2, file.second);
        auto res = insert->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }
    if (!files.empty()) {
        auto feature = db.prepare(
            "INSERT INTO features(content_group_id, extractor, version) VALUES(?, 'test', 'v1')");
        NT_VERIFY(feature.has_value());
        feature->bind(1, files.front().second);
        auto res = feature->exec();
        NT_VERIFY2(res.has_value(), res ? "" : res.error());
    }
    if (withEmbeddings) {
        NT_VERIFY2(execSql(db,
                       "CREATE TABLE embeddings("
                       " content_group_id INTEGER PRIMARY KEY, model TEXT NOT NULL,"
                       " version TEXT NOT NULL, dim INTEGER NOT NULL, vector BLOB NOT NULL)",
                       &error),
            error);
        NT_VERIFY2(execSql(db,
                       "CREATE TABLE track_neighbors("
                       " content_group_id INTEGER NOT NULL, neighbor_group_id INTEGER NOT NULL,"
                       " rank INTEGER NOT NULL, cosine REAL NOT NULL,"
                       " PRIMARY KEY(content_group_id, rank))",
                       &error),
            error);
        for (const auto &file : files) {
            auto embedding = db.prepare(
                "INSERT OR IGNORE INTO embeddings(content_group_id, model, version, dim, vector)"
                " VALUES(?, 'test-clap', 'v1', 2, x'0000803f00000000')");
            NT_VERIFY(embedding.has_value());
            embedding->bind(1, file.second);
            auto res = embedding->exec();
            NT_VERIFY2(res.has_value(), res ? "" : res.error());
        }
        if (files.size() >= 2) {
            auto neighbor = db.prepare(
                "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine)"
                " VALUES(?, ?, ?, 0.5)");
            NT_VERIFY(neighbor.has_value());
            neighbor->bind(1, files.at(0).second);
            neighbor->bind(2, files.at(1).second);
            neighbor->bind(3, 1);
            auto res1 = neighbor->exec();
            NT_VERIFY2(res1.has_value(), res1 ? "" : res1.error());
            neighbor->resetAndClear();
            neighbor->bind(1, files.at(1).second);
            neighbor->bind(2, files.at(0).second);
            neighbor->bind(3, 1);
            auto res2 = neighbor->exec();
            NT_VERIFY2(res2.has_value(), res2 ? "" : res2.error());
        }
    }
}

const GenreCuration::ReportRow *findGenre(const std::vector<GenreCuration::ReportRow> &rows, const std::string &genre)
{
    const std::string folded = GenreTags::folded(genre);
    for (const GenreCuration::ReportRow &row : rows) {
        if (row.genre == folded) {
            return &row;
        }
    }
    return nullptr;
}

} // namespace

void CurationDialogDataTest::aliasValidationFoldsAndRejectsSelf()
{
    const GenreCuration::AliasValidation valid =
        GenreCuration::validateAlias("  Alt Rock  ", " Rock ");
    NT_VERIFY(valid.ok());
    NT_COMPARE(valid.aliasFolded, std::string("alt rock"));
    NT_COMPARE(valid.canonicalFolded, std::string("rock"));

    const GenreCuration::AliasValidation self =
        GenreCuration::validateAlias("Rock", " rock ");
    NT_VERIFY(!self.ok());
    NT_VERIFY(self.error.find("different") != std::string::npos);
}

void CurationDialogDataTest::genreReportRowsMarkAliasAndIgnoredGenres()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("curation-genre-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError());
    NT_VERIFY2(db.upsertTrack(makeTrack(dir.filePathString("a.flac"), "A", "Artist A", "Alt Rock")),
        db.lastError());
    NT_VERIFY2(db.upsertTrack(makeTrack(dir.filePathString("b.flac"), "B", "Artist B", "Rock")),
        db.lastError());
    NT_VERIFY2(db.upsertTrack(makeTrack(dir.filePathString("c.flac"), "C", "Artist C", "Pop")),
        db.lastError());
    NT_VERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError());
    NT_VERIFY2(db.setRadioGenreIgnored("Pop", true), db.lastError());

    int tagged = 0;
    const std::vector<GenreCuration::ReportRow> rows = GenreCuration::buildReportRows(db, &tagged);
    NT_COMPARE(tagged, 3);
    const GenreCuration::ReportRow *alt = findGenre(rows, "Alt Rock");
    NT_VERIFY(alt != nullptr);
    NT_COMPARE(alt->canonical, std::string("rock"));
    NT_COMPARE(alt->status, std::string("alias"));
    const GenreCuration::ReportRow *pop = findGenre(rows, "Pop");
    NT_VERIFY(pop != nullptr);
    NT_COMPARE(pop->status, std::string("ignored"));
}

void CurationDialogDataTest::genreReportComparesLettersOfEveryScript()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("curation-scripts-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError());
    int index = 0;
    for (const char *genre : {"Pop", "한국 Pop", "日本 Pop", "J-Pop", "J Pop", "шансон-рок", "шансон рок"}) {
        const std::string name = std::to_string(++index);
        NT_VERIFY2(db.upsertTrack(makeTrack(dir.filePathString(name + ".flac"), name, "Artist", genre)),
            db.lastError());
    }
    const std::vector<GenreCuration::ReportRow> rows = GenreCuration::buildReportRows(db);
    const auto nearDuplicate = [&rows](const std::string &genre) {
        const GenreCuration::ReportRow *row = findGenre(rows, genre);
        NT_VERIFY(row != nullptr);
        for (const std::string &flag : row->flags) {
            if (flag.starts_with("neardup:")) return flag.substr(8);
        }
        return std::string{};
    };
    NT_COMPARE(nearDuplicate("Pop"), std::string{});
    NT_COMPARE(nearDuplicate("한국 Pop"), std::string{});
    NT_COMPARE(nearDuplicate("日本 Pop"), std::string{});
    NT_COMPARE(nearDuplicate("J-Pop"), std::string("j pop"));
    NT_COMPARE(nearDuplicate("шансон-рок"), std::string("шансон рок"));
}

void CurationDialogDataTest::statusSummaryIncludesEmbeddingCoverage()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string one = dir.filePathString("one.flac");
    const std::string two = dir.filePathString("two.flac");
    const std::filesystem::path features = dir.filePath("features.sqlite");
    createFeatureDb(features, {{one, 10}, {two, 11}}, true);

    const AudioAnalysisData::StatusSummary summary = AudioAnalysisData::loadStatus(features.string());
    NT_VERIFY(summary.found);
    NT_VERIFY(summary.open);
    NT_COMPARE(summary.schemaVersion, 3);
    NT_COMPARE(summary.status.dspVersion, std::string("muzaiten-dsp-test"));
    NT_COMPARE(summary.status.files, std::int64_t{2});
    NT_COMPARE(summary.status.groups, std::int64_t{2});
    NT_COMPARE(summary.status.featured, std::int64_t{1});
    NT_COMPARE(summary.status.featuredFresh, std::int64_t{0});
    NT_COMPARE(summary.status.featuredStale, std::int64_t{1});
    NT_COMPARE(summary.status.expectedDspVersion, std::string(Dsp::kDspVersion));
    NT_COMPARE(summary.status.embeddedGroups, std::int64_t{2});
    NT_COMPARE(summary.status.embeddingModel, std::string("test-clap"));
    NT_COMPARE(summary.status.embeddingVersion, std::string("v1"));
    NT_COMPARE(summary.status.neighborRows, std::int64_t{2});
    NT_VERIFY(summary.lastRun.present);
    NT_COMPARE(summary.lastRun.elapsedSecs, 2530.0);
    NT_COMPARE(summary.lastRun.scanned, 12);
    NT_COMPARE(summary.lastRun.skipped, 3);
    NT_COMPARE(summary.lastRun.failed, 1);
    NT_COMPARE(summary.lastRun.meanMsPerTrack, 1200.5);
    NT_COMPARE(summary.lastRun.power, std::string("background"));
}

void CurationDialogDataTest::audioAnalysisProgressLabelsAreHumanReadable()
{
    AudioAnalysisData::LiveStatus status;
    status.phase = AudioAnalysisData::LiveStatus::Phase::AnalyzingFiles;
    status.analyzed = 1234;
    status.total = 56789;
    status.rate = 1.4;
    status.etaSecs = 3900;
    status.elapsedSecs = 192;
    NT_COMPARE(AudioAnalysisData::compactDuration(3900), std::string("1h05m"));
    NT_COMPARE(AudioAnalysisData::compactDuration(750), std::string("12m30s"));
    NT_COMPARE(AudioAnalysisData::compactDuration(45), std::string("45s"));
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string("Analyzing\xE2\x80\xA6 1234/56789 \xC2\xB7 1.4/s \xC2\xB7 ~1h05m left \xC2\xB7 03:12 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::WritingFeatures;
    status.analyzed = 700;
    status.total = 70590;
    status.rate = 0.5;
    status.etaSecs = 139780;
    status.elapsedSecs = 7200;
    NT_COMPARE(AudioAnalysisData::phaseLabel(status.phase), std::string("Writing features"));
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string("Writing features\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::SemanticEmbeddings;
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string(
            "Generating semantic embeddings\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));
    status.phase = AudioAnalysisData::LiveStatus::Phase::SemanticNeighbors;
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string(
            "Building similarity neighbors\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::ModelDownload;
    status.analyzed = 197500000;
    status.total = 790000000;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 60;
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string("Downloading semantic model\xE2\x80\xA6 25.0% \xC2\xB7 01:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::ModelConvert;
    status.analyzed = 3;
    status.total = 5;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 12;
    NT_COMPARE(AudioAnalysisData::phaseLabel(status.phase), std::string("Preparing model"));
    NT_COMPARE(AudioAnalysisData::progressLabel(status),
        std::string("Preparing model\xE2\x80\xA6 3/5 steps \xC2\xB7 00:12 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::Grouping;
    status.analyzed = 0;
    status.total = 0;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 12;
    NT_COMPARE(AudioAnalysisData::progressLabel(status), std::string("Grouping\xE2\x80\xA6 \xC2\xB7 00:12 elapsed"));

    NT_COMPARE(AudioAnalysisData::finalSummary(1234, 56, 2, 1201, 2530.0),
        std::string("Audio analysis: scanned 1234, skipped 56, failed 2, groups 1201 in 42m 10s (2.1s/track)"));
    NT_COMPARE(AudioAnalysisData::finalSummary(1234, 56, 2, 1201, 2530.0, 64012),
        std::string("Audio analysis: scanned 1234, skipped 56, failed 2, groups 1201, features written 64012 in 42m 10s (2.1s/track)"));
}

void CurationDialogDataTest::duplicateGroupsRankCopiesAndRespectPins()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string lowPath = dir.filePathString("low.mp3");
    const std::string highPath = dir.filePathString("high.flac");
    Database db("curation-duplicates-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError());
    NT_VERIFY2(db.upsertTrack(makeTrack(lowPath, "Low", "Artist", {}, "mp3", 0, 44100, 320)),
        db.lastError());
    NT_VERIFY2(db.upsertTrack(makeTrack(highPath, "High", "Artist", {}, "flac", 24, 96000, 0)),
        db.lastError());

    const std::filesystem::path featuresPath = dir.filePath("features.sqlite");
    createFeatureDb(featuresPath, {{lowPath, 10}, {highPath, 10}});
    FeatureStore features(featuresPath.string());
    NT_VERIFY(features.isOpen());

    std::vector<AudioAnalysisData::DuplicateGroup> groups = AudioAnalysisData::loadDuplicateGroups(db, features);
    NT_COMPARE(groups.size(), std::size_t{1});
    NT_COMPARE(groups.front().bestPath, highPath);
    NT_VERIFY(groups.front().copies.front().best);

    NT_VERIFY2(db.setContentGroupPin(10, lowPath), db.lastError());
    groups = AudioAnalysisData::loadDuplicateGroups(db, features);
    NT_COMPARE(groups.size(), std::size_t{1});
    NT_COMPARE(groups.front().bestPath, lowPath);
    NT_COMPARE(groups.front().copies.front().path, lowPath);
    NT_VERIFY(groups.front().copies.front().pinned);
}

NT_MAIN(CurationDialogDataTest)
