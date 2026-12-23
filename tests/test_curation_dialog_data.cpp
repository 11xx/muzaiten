#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "TestSqlUtilQt.h"
#include "features/FeatureStore.h"
#include "indexer/DspVersion.h"
#include "reco/GenreCuration.h"
#include "features/AudioAnalysisData.h"

#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

class CurationDialogDataTest final : public QObject {
    Q_OBJECT

private slots:
    void aliasValidationFoldsAndRejectsSelf();
    void genreReportRowsMarkAliasAndIgnoredGenres();
    void statusSummaryIncludesEmbeddingCoverage();
    void audioAnalysisProgressLabelsAreHumanReadable();
    void duplicateGroupsRankCopiesAndRespectPins();
};

namespace {

Track makeTrack(const QString &path, const QString &title, const QString &artist,
                const QString &genre = {}, const QString &codec = {},
                int bitDepth = 0, int sampleRateHz = 0, int bitrateKbps = 0)
{
    const QFileInfo info(path);
    Track track;
    track.path = path.toStdString();
    track.parentDir = info.path().toStdString();
    track.filename = info.fileName().toStdString();
    track.title = title.toStdString();
    track.artistName = artist.toStdString();
    track.albumArtistName = artist.toStdString();
    track.albumTitle = "Album";
    track.durationMs = 240000;
    track.fileSize = 1024;
    track.fileMtime = 1234;
    track.codec = codec.toStdString();
    track.bitDepth = bitDepth;
    track.sampleRateHz = sampleRateHz;
    track.bitrateKbps = bitrateKbps;
    if (!genre.isEmpty()) {
        MetadataBlob::FullMetadata metadata;
        metadata.tags.emplace("GENRE", std::vector<std::string>{genre.toStdString()});
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(metadata);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    return track;
}

bool execSql(muzaiten::native::SqliteDb &db, const QString &sql, QString *error)
{
    if (auto res = db.exec(SqlUtil::toUtf8(sql)); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + sql;
    }
    return false;
}

void createFeatureDb(const QString &path, const QVector<QPair<QString, qint64>> &files,
                     bool withEmbeddings = false)
{
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    QVERIFY(opened.has_value());
    auto &db = *opened;
    QString error;
    QVERIFY2(execSql(db, QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"), &error),
             qPrintable(error));
    QVERIFY2(execSql(db, QStringLiteral(
                         "INSERT INTO meta(key, value) VALUES"
                         "('schema_version', '3'),"
                         "('dsp_version', 'muzaiten-dsp-test'),"
                         "('last_scan_finished_at', '1767225600'),"
                         "('last_scan_elapsed_secs', '2530.0'),"
                         "('last_scan_scanned', '12'),"
                         "('last_scan_skipped', '3'),"
                         "('last_scan_failed', '1'),"
                         "('last_scan_mean_ms_per_track', '1200.5'),"
                         "('last_scan_power', 'background')"),
                     &error),
             qPrintable(error));
    QVERIFY2(execSql(db, QStringLiteral(
                         "CREATE TABLE files("
                         " path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                         " duration_ms INTEGER, decode_hash TEXT, chromaprint_fp BLOB,"
                         " content_group_id INTEGER, analyzed_at INTEGER NOT NULL,"
                         " status TEXT NOT NULL DEFAULT 'ok')"),
                     &error),
             qPrintable(error));
    QVERIFY2(execSql(db, QStringLiteral("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)"), &error),
             qPrintable(error));
    QVERIFY2(execSql(db, QStringLiteral(
                         "CREATE TABLE features("
                         " content_group_id INTEGER PRIMARY KEY, tempo_bpm REAL, loudness_lufs REAL,"
                         " loudness_std_db REAL, spectral_centroid_mean_hz REAL,"
                         " spectral_centroid_std_hz REAL, spectral_flatness_mean REAL,"
                         " zero_crossing_rate REAL, onset_rate_hz REAL, energy REAL,"
                         " extractor TEXT NOT NULL, version TEXT NOT NULL)"),
                     &error),
             qPrintable(error));
    QSet<qint64> insertedGroups;
    for (const auto &file : files) {
        if (!insertedGroups.contains(file.second)) {
            auto group = db.prepare("INSERT INTO content_groups(id) VALUES(?)");
            QVERIFY(group.has_value());
            group->bind(1, file.second);
            auto res = group->exec();
            QVERIFY2(res.has_value(), res.error().c_str());
            insertedGroups.insert(file.second);
        }
        auto insert = db.prepare(
            "INSERT INTO files(path, mtime, size, content_group_id, analyzed_at, status)"
            " VALUES(?, 1, 1024, ?, 100, 'ok')");
        QVERIFY(insert.has_value());
        SqlUtil::bindText(*insert, 1, file.first);
        insert->bind(2, file.second);
        auto res = insert->exec();
        QVERIFY2(res.has_value(), res.error().c_str());
    }
    if (!files.isEmpty()) {
        auto feature = db.prepare(
            "INSERT INTO features(content_group_id, extractor, version) VALUES(?, 'test', 'v1')");
        QVERIFY(feature.has_value());
        feature->bind(1, files.first().second);
        auto res = feature->exec();
        QVERIFY2(res.has_value(), res.error().c_str());
    }
    if (withEmbeddings) {
        QVERIFY2(execSql(db, QStringLiteral(
                             "CREATE TABLE embeddings("
                             " content_group_id INTEGER PRIMARY KEY, model TEXT NOT NULL,"
                             " version TEXT NOT NULL, dim INTEGER NOT NULL, vector BLOB NOT NULL)"),
                         &error),
                 qPrintable(error));
        QVERIFY2(execSql(db, QStringLiteral(
                             "CREATE TABLE track_neighbors("
                             " content_group_id INTEGER NOT NULL, neighbor_group_id INTEGER NOT NULL,"
                             " rank INTEGER NOT NULL, cosine REAL NOT NULL,"
                             " PRIMARY KEY(content_group_id, rank))"),
                         &error),
                 qPrintable(error));
        for (const auto &file : files) {
            auto embedding = db.prepare(
                "INSERT OR IGNORE INTO embeddings(content_group_id, model, version, dim, vector)"
                " VALUES(?, 'test-clap', 'v1', 2, x'0000803f00000000')");
            QVERIFY(embedding.has_value());
            embedding->bind(1, file.second);
            auto res = embedding->exec();
            QVERIFY2(res.has_value(), res.error().c_str());
        }
        if (files.size() >= 2) {
            auto neighbor = db.prepare(
                "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine)"
                " VALUES(?, ?, ?, 0.5)");
            QVERIFY(neighbor.has_value());
            neighbor->bind(1, files.at(0).second);
            neighbor->bind(2, files.at(1).second);
            neighbor->bind(3, 1);
            auto res1 = neighbor->exec();
            QVERIFY2(res1.has_value(), res1.error().c_str());
            neighbor->resetAndClear();
            neighbor->bind(1, files.at(1).second);
            neighbor->bind(2, files.at(0).second);
            neighbor->bind(3, 1);
            auto res2 = neighbor->exec();
            QVERIFY2(res2.has_value(), res2.error().c_str());
        }
    }
}

const GenreCuration::ReportRow *findGenre(const std::vector<GenreCuration::ReportRow> &rows, const QString &genre)
{
    const std::string folded = GenreTags::folded(genre.toStdString());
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
    QVERIFY(valid.ok());
    QCOMPARE(valid.aliasFolded, std::string("alt rock"));
    QCOMPARE(valid.canonicalFolded, std::string("rock"));

    const GenreCuration::AliasValidation self =
        GenreCuration::validateAlias("Rock", " rock ");
    QVERIFY(!self.ok());
    QVERIFY(self.error.find("different") != std::string::npos);
}

void CurationDialogDataTest::genreReportRowsMarkAliasAndIgnoredGenres()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db(("curation-genre-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()));
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(makeTrack(dir.filePath(QStringLiteral("a.flac")), QStringLiteral("A"), QStringLiteral("Artist A"), QStringLiteral("Alt Rock"))),
             db.lastError().c_str());
    QVERIFY2(db.upsertTrack(makeTrack(dir.filePath(QStringLiteral("b.flac")), QStringLiteral("B"), QStringLiteral("Artist B"), QStringLiteral("Rock"))),
             db.lastError().c_str());
    QVERIFY2(db.upsertTrack(makeTrack(dir.filePath(QStringLiteral("c.flac")), QStringLiteral("C"), QStringLiteral("Artist C"), QStringLiteral("Pop"))),
             db.lastError().c_str());
    QVERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError().c_str());
    QVERIFY2(db.setRadioGenreIgnored("Pop", true), db.lastError().c_str());

    int tagged = 0;
    const std::vector<GenreCuration::ReportRow> rows = GenreCuration::buildReportRows(db, &tagged);
    QCOMPARE(tagged, 3);
    const GenreCuration::ReportRow *alt = findGenre(rows, QStringLiteral("Alt Rock"));
    QVERIFY(alt != nullptr);
    QCOMPARE(alt->canonical, std::string("rock"));
    QCOMPARE(alt->status, std::string("alias"));
    const GenreCuration::ReportRow *pop = findGenre(rows, QStringLiteral("Pop"));
    QVERIFY(pop != nullptr);
    QCOMPARE(pop->status, std::string("ignored"));
}

void CurationDialogDataTest::statusSummaryIncludesEmbeddingCoverage()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString one = dir.filePath(QStringLiteral("one.flac"));
    const QString two = dir.filePath(QStringLiteral("two.flac"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createFeatureDb(features, {{one, 10}, {two, 11}}, true);

    const AudioAnalysisData::StatusSummary summary = AudioAnalysisData::loadStatus(features.toStdString());
    QVERIFY(summary.found);
    QVERIFY(summary.open);
    QCOMPARE(summary.schemaVersion, 3);
    QCOMPARE(summary.status.dspVersion, std::string("muzaiten-dsp-test"));
    QCOMPARE(summary.status.files, std::int64_t(2));
    QCOMPARE(summary.status.groups, std::int64_t(2));
    QCOMPARE(summary.status.featured, std::int64_t(1));
    QCOMPARE(summary.status.featuredFresh, std::int64_t(0));
    QCOMPARE(summary.status.featuredStale, std::int64_t(1));
    QCOMPARE(summary.status.expectedDspVersion, std::string(Dsp::kDspVersion));
    QCOMPARE(summary.status.embeddedGroups, std::int64_t(2));
    QCOMPARE(summary.status.embeddingModel, std::string("test-clap"));
    QCOMPARE(summary.status.embeddingVersion, std::string("v1"));
    QCOMPARE(summary.status.neighborRows, std::int64_t(2));
    QVERIFY(summary.lastRun.present);
    QCOMPARE(summary.lastRun.elapsedSecs, 2530.0);
    QCOMPARE(summary.lastRun.scanned, 12);
    QCOMPARE(summary.lastRun.skipped, 3);
    QCOMPARE(summary.lastRun.failed, 1);
    QCOMPARE(summary.lastRun.meanMsPerTrack, 1200.5);
    QCOMPARE(summary.lastRun.power, std::string("background"));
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
    QCOMPARE(AudioAnalysisData::compactDuration(3900), std::string("1h05m"));
    QCOMPARE(AudioAnalysisData::compactDuration(750), std::string("12m30s"));
    QCOMPARE(AudioAnalysisData::compactDuration(45), std::string("45s"));
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string("Analyzing\xE2\x80\xA6 1234/56789 \xC2\xB7 1.4/s \xC2\xB7 ~1h05m left \xC2\xB7 03:12 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::WritingFeatures;
    status.analyzed = 700;
    status.total = 70590;
    status.rate = 0.5;
    status.etaSecs = 139780;
    status.elapsedSecs = 7200;
    QCOMPARE(AudioAnalysisData::phaseLabel(status.phase), std::string("Writing features"));
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string("Writing features\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::SemanticEmbeddings;
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string(
                 "Generating semantic embeddings\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));
    status.phase = AudioAnalysisData::LiveStatus::Phase::SemanticNeighbors;
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string(
                 "Building similarity neighbors\xE2\x80\xA6 700/70590 groups \xC2\xB7 0.5/s \xC2\xB7 ~38h49m left \xC2\xB7 2:00:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::ModelDownload;
    status.analyzed = 197500000;
    status.total = 790000000;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 60;
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string("Downloading semantic model\xE2\x80\xA6 25.0% \xC2\xB7 01:00 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::ModelConvert;
    status.analyzed = 3;
    status.total = 5;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 12;
    QCOMPARE(AudioAnalysisData::phaseLabel(status.phase), std::string("Preparing model"));
    QCOMPARE(AudioAnalysisData::progressLabel(status),
             std::string("Preparing model\xE2\x80\xA6 3/5 steps \xC2\xB7 00:12 elapsed"));

    status.phase = AudioAnalysisData::LiveStatus::Phase::Grouping;
    status.analyzed = 0;
    status.total = 0;
    status.rate = -1.0;
    status.etaSecs.reset();
    status.elapsedSecs = 12;
    QCOMPARE(AudioAnalysisData::progressLabel(status), std::string("Grouping\xE2\x80\xA6 \xC2\xB7 00:12 elapsed"));

    QCOMPARE(AudioAnalysisData::finalSummary(1234, 56, 2, 1201, 2530.0),
             std::string("Audio analysis: scanned 1234, skipped 56, failed 2, groups 1201 in 42m 10s (2.1s/track)"));
    QCOMPARE(AudioAnalysisData::finalSummary(1234, 56, 2, 1201, 2530.0, 64012),
             std::string("Audio analysis: scanned 1234, skipped 56, failed 2, groups 1201, features written 64012 in 42m 10s (2.1s/track)"));
}

void CurationDialogDataTest::duplicateGroupsRankCopiesAndRespectPins()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString lowPath = dir.filePath(QStringLiteral("low.mp3"));
    const QString highPath = dir.filePath(QStringLiteral("high.flac"));
    Database db(("curation-duplicates-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()));
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(makeTrack(lowPath, QStringLiteral("Low"), QStringLiteral("Artist"), {},
                                      QStringLiteral("mp3"), 0, 44100, 320)),
             db.lastError().c_str());
    QVERIFY2(db.upsertTrack(makeTrack(highPath, QStringLiteral("High"), QStringLiteral("Artist"), {},
                                      QStringLiteral("flac"), 24, 96000, 0)),
             db.lastError().c_str());

    const QString featuresPath = dir.filePath(QStringLiteral("features.sqlite"));
    createFeatureDb(featuresPath, {{lowPath, 10}, {highPath, 10}});
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());

    std::vector<AudioAnalysisData::DuplicateGroup> groups = AudioAnalysisData::loadDuplicateGroups(db, features);
    QCOMPARE(groups.size(), std::size_t(1));
    QCOMPARE(groups.front().bestPath, highPath.toStdString());
    QVERIFY(groups.front().copies.front().best);

    QVERIFY2(db.setContentGroupPin(10, lowPath.toStdString()), db.lastError().c_str());
    groups = AudioAnalysisData::loadDuplicateGroups(db, features);
    QCOMPARE(groups.size(), std::size_t(1));
    QCOMPARE(groups.front().bestPath, lowPath.toStdString());
    QCOMPARE(groups.front().copies.front().path, lowPath.toStdString());
    QVERIFY(groups.front().copies.front().pinned);
}

QTEST_MAIN(CurationDialogDataTest)
#include "test_curation_dialog_data.moc"
