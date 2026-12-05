#include "indexer/Dsp.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariant>
#include <QVector>
#include <QtEndian>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

class IndexerScanTest final : public QObject {
    Q_OBJECT

private slots:
    void generatedFixtureMatrixWritesSchemaV5Features();
    void groupIdsStayStableWhenLibraryGrows();
    void incrementalRegroupSplitsAndMergesAffectedGroup();
    void contentGroupLookupIsIndexed();
    void powerOptionsReportEffectiveJobs();
    void cancelPersistsCompletedRowsAndRerunSkipsThem();
    void incrementalRescanPreservesFeatureRows();
    void featurePhaseProgressAndStaleDenom();
    void featurePhaseCancelPreservesWrittenRows();
    void lateNativeCompletionCancelReportsCanceled_data();
    void lateNativeCompletionCancelReportsCanceled();
    void schemaV3StoreUpgradesInPlaceKeepingFeatureRows();
    void interruptedSemanticMigrationResumesWithoutDuplicateRows();
    void providerStatusAllowsSlowModelInspection();
    void forcedRefreshCopiesWithoutTouchingAudio();
    void orphanedFileFeatureRowsAreSwept();
    void decodeCeilingReportsOversizedWithoutPartialWrite();
    void replacingAnalyzedFileWithOversizedClearsFileFeatures();
    void semanticProviderCancelEmitsTerminalResult_data();
    void semanticProviderCancelEmitsTerminalResult();
    void semanticProviderCancelWithPinnedWalReaderFinishesUnderDeadline();
    void decodeBudgetBoundsReservationsWithoutChangingResults();
    void refreshCheckpointsWalToZero();
};

namespace {

constexpr double kFingerprintBerGate = 0.05;
constexpr int kChromaprintOffsetFrames = 3;

QString muzaitenIndexPath()
{
    QDir buildDir(QCoreApplication::applicationDirPath());
    buildDir.cdUp();
    return buildDir.filePath(QStringLiteral("muzaiten"));
}

void requireTool(const QString &name)
{
    if (QStandardPaths::findExecutable(name).isEmpty()) {
        QSKIP(qPrintable(QStringLiteral("%1 is not installed").arg(name)));
    }
}

bool runProcess(const QString &program, const QStringList &arguments, QByteArray *stdoutBytes,
                QByteArray *stderrBytes, QString *error)
{
    QProcess process;
    process.start(program, program == muzaitenIndexPath()
        ? QStringList{QStringLiteral("features")} + arguments : arguments);
    if (!process.waitForStarted(5000)) {
        if (error != nullptr) {
            *error = QStringLiteral("could not start %1").arg(program);
        }
        return false;
    }
    if (!process.waitForFinished(10 * 60 * 1000)) {
        process.kill();
        process.waitForFinished(1000);
        if (error != nullptr) {
            *error = QStringLiteral("%1 timed out").arg(program);
        }
        return false;
    }
    const QByteArray capturedStdout = process.readAllStandardOutput();
    const QByteArray capturedStderr = process.readAllStandardError();
    if (stdoutBytes != nullptr) {
        *stdoutBytes = capturedStdout;
    }
    if (stderrBytes != nullptr) {
        *stderrBytes = capturedStderr;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (error != nullptr) {
            *error = QStringLiteral("%1 exited %2: %3")
                         .arg(program)
                         .arg(process.exitCode())
                         .arg(QString::fromUtf8(capturedStderr).trimmed());
        }
        return false;
    }
    return true;
}

void ffmpeg(const QStringList &arguments)
{
    QString error;
    QByteArray stderrBytes;
    QStringList args{
        QStringLiteral("-hide_banner"),
        QStringLiteral("-loglevel"),
        QStringLiteral("error"),
        QStringLiteral("-y"),
    };
    args.append(arguments);
    QVERIFY2(runProcess(QStringLiteral("ffmpeg"), args, nullptr, &stderrBytes, &error),
             qPrintable(error.isEmpty() ? QString::fromUtf8(stderrBytes) : error));
}

QJsonObject runIndexer(const QStringList &arguments, QByteArray *stderrBytes = nullptr)
{
    QStringList effectiveArguments = arguments;
    if (effectiveArguments.value(0) == QLatin1String("refresh")
        && !effectiveArguments.contains(QStringLiteral("--semantic"))
        && !effectiveArguments.contains(QStringLiteral("--no-semantic"))) {
        effectiveArguments.append(QStringLiteral("--no-semantic"));
    }
    QByteArray stdoutBytes;
    QByteArray capturedStderr;
    QString error;
    if (!runProcess(muzaitenIndexPath(), effectiveArguments, &stdoutBytes, &capturedStderr, &error)) {
        const QByteArray message = (error.isEmpty() ? QString::fromUtf8(capturedStderr) : error).toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    const bool jsonl = effectiveArguments.contains(QStringLiteral("--progress=jsonl"));
    if (stderrBytes != nullptr) {
        *stderrBytes = jsonl ? stdoutBytes : capturedStderr;
    }

    QJsonParseError parseError;
    QByteArray resultBytes = stdoutBytes;
    if (jsonl) {
        const QList<QByteArray> lines = stdoutBytes.trimmed().split('\n');
        if (!lines.isEmpty()) {
            const QJsonDocument terminal = QJsonDocument::fromJson(lines.last(), &parseError);
            if (terminal.isObject()
                && terminal.object().value(QStringLiteral("event")).toString() == QLatin1String("result")) {
                return terminal.object().value(QStringLiteral("result")).toObject();
            }
        }
    }
    const QJsonDocument document = QJsonDocument::fromJson(resultBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        const QByteArray message = QStringLiteral("invalid indexer JSON: %1\n%2")
                                       .arg(parseError.errorString(), QString::fromUtf8(stdoutBytes))
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    return document.object();
}

QJsonObject parseJsonObject(const QByteArray &bytes)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        const QByteArray message = QStringLiteral("invalid JSON: %1\n%2")
                                       .arg(parseError.errorString(), QString::fromUtf8(bytes))
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    return document.object();
}

QJsonObject parseJsonlResult(const QByteArray &bytes)
{
    const QList<QByteArray> lines = bytes.trimmed().split('\n');
    if (lines.isEmpty()) {
        return {};
    }
    const QJsonObject terminal = parseJsonObject(lines.last());
    return terminal.value(QStringLiteral("result")).toObject();
}

QByteArray encodeFingerprint(const QJsonArray &fingerprint)
{
    QByteArray blob;
    blob.resize(static_cast<qsizetype>(fingerprint.size() * static_cast<qsizetype>(sizeof(qint32))));
    auto *data = reinterpret_cast<uchar *>(blob.data());
    for (qsizetype index = 0; index < fingerprint.size(); ++index) {
        const auto raw = static_cast<quint32>(fingerprint.at(index).toDouble());
        qToLittleEndian<qint32>(static_cast<qint32>(raw),
                                data + index * static_cast<qsizetype>(sizeof(qint32)));
    }
    return blob;
}

QByteArray fpcalcFingerprint(const QString &path)
{
    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    QString error;
    const QStringList args{
        QStringLiteral("-raw"),
        QStringLiteral("-json"),
        QStringLiteral("-length"),
        QStringLiteral("120"),
        path,
    };
    if (!runProcess(QStringLiteral("fpcalc"), args, &stdoutBytes, &stderrBytes, &error)) {
        const QByteArray message = (error.isEmpty() ? QString::fromUtf8(stderrBytes) : error).toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    const QJsonObject object = parseJsonObject(stdoutBytes);
    return encodeFingerprint(object.value(QStringLiteral("fingerprint")).toArray());
}

std::vector<qint32> decodeFingerprint(const QByteArray &blob)
{
    std::vector<qint32> values;
    if (blob.size() % static_cast<qsizetype>(sizeof(qint32)) != 0) {
        return values;
    }
    const qsizetype count = blob.size() / static_cast<qsizetype>(sizeof(qint32));
    values.reserve(static_cast<std::size_t>(count));
    const auto *data = reinterpret_cast<const uchar *>(blob.constData());
    for (qsizetype index = 0; index < count; ++index) {
        values.push_back(qFromLittleEndian<qint32>(
            data + index * static_cast<qsizetype>(sizeof(qint32))));
    }
    return values;
}

double bitErrorRate(const std::vector<qint32> &left, const std::vector<qint32> &right, int offset)
{
    const std::size_t leftStart = offset >= 0 ? static_cast<std::size_t>(offset) : 0;
    const std::size_t rightStart = offset < 0 ? static_cast<std::size_t>(-offset) : 0;
    if (leftStart >= left.size() || rightStart >= right.size()) {
        return std::numeric_limits<double>::infinity();
    }
    const std::size_t overlap = std::min(left.size() - leftStart, right.size() - rightStart);
    if (overlap == 0) {
        return std::numeric_limits<double>::infinity();
    }
    quint64 errors = 0;
    for (std::size_t index = 0; index < overlap; ++index) {
        const std::uint32_t diff = static_cast<std::uint32_t>(
            left[leftStart + index] ^ right[rightStart + index]);
        errors += std::popcount(diff);
    }
    return static_cast<double>(errors) / (static_cast<double>(overlap) * 32.0);
}

double bestBitErrorRate(const QByteArray &leftBlob, const QByteArray &rightBlob)
{
    const std::vector<qint32> left = decodeFingerprint(leftBlob);
    const std::vector<qint32> right = decodeFingerprint(rightBlob);
    double best = std::numeric_limits<double>::infinity();
    for (int offset = -kChromaprintOffsetFrames; offset <= kChromaprintOffsetFrames; ++offset) {
        best = std::min(best, bitErrorRate(left, right, offset));
    }
    return best;
}

bool execSql(QSqlQuery &query, const QString &sql, QString *error)
{
    if (query.exec(sql)) {
        return true;
    }
    if (error != nullptr) {
        *error = query.lastError().text() + QStringLiteral(": ") + sql;
    }
    return false;
}

QPair<qint64, qint64> fileStats(const QString &path)
{
    const QFileInfo info(path);
    return {info.lastModified().toSecsSinceEpoch(), info.size()};
}

void createLibrary(const QString &path, const QStringList &files)
{
    const QString connectionName =
        QStringLiteral("indexer-scan-library-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(path);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QString error;
        QVERIFY2(execSql(query, QStringLiteral(
                                   "CREATE TABLE tracks("
                                   " path TEXT PRIMARY KEY,"
                                   " file_mtime INTEGER NOT NULL,"
                                   " file_size INTEGER NOT NULL,"
                                   " duration_ms INTEGER,"
                                   " scan_error TEXT,"
                                   " missing INTEGER NOT NULL DEFAULT 0)"),
                         &error),
                 qPrintable(error));

        for (const QString &file : files) {
            const QPair<qint64, qint64> stats = fileStats(file);
            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
                "VALUES(?, ?, ?, 210000, 0)"));
            insert.addBindValue(file);
            insert.addBindValue(stats.first);
            insert.addBindValue(stats.second);
            QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
}

QSqlDatabase openReadOnly(const QString &path, QString *connectionName)
{
    *connectionName = QStringLiteral("indexer-scan-read-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), *connectionName);
    db.setDatabaseName(path);
    db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
    return db;
}

qint64 groupFor(QSqlDatabase &db, const QString &path)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT content_group_id FROM files WHERE path = ?"));
    query.addBindValue(path);
    if (!query.exec() || !query.next()) {
        const QByteArray message = QStringLiteral("missing content group for %1: %2")
                                       .arg(path, query.lastError().text())
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return -1;
    }
    return query.value(0).toLongLong();
}

QString decodeHashFor(QSqlDatabase &db, const QString &path)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT decode_hash FROM files WHERE path = ?"));
    query.addBindValue(path);
    if (!query.exec() || !query.next()) {
        const QByteArray message = QStringLiteral("missing decode hash for %1: %2")
                                       .arg(path, query.lastError().text())
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    return query.value(0).toString();
}

QByteArray chromaprintFor(QSqlDatabase &db, const QString &path)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT chromaprint_fp FROM files WHERE path = ?"));
    query.addBindValue(path);
    if (!query.exec() || !query.next()) {
        const QByteArray message = QStringLiteral("missing chromaprint for %1: %2")
                                       .arg(path, query.lastError().text())
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    return query.value(0).toByteArray();
}

void replaceStoredFingerprint(QSqlDatabase &db, const QString &path, const QByteArray &fingerprint)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("UPDATE files SET chromaprint_fp = ? WHERE path = ?"));
    query.addBindValue(fingerprint);
    query.addBindValue(path);
    QVERIFY2(query.exec(), qPrintable(query.lastError().text()));
}

std::optional<double> optionalFeature(QSqlDatabase &db, qint64 groupId, const QString &column)
{
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT %1 FROM features WHERE content_group_id = ?").arg(column));
    query.addBindValue(groupId);
    if (!query.exec() || !query.next()) {
        const QByteArray message = QStringLiteral("missing feature %1 for group %2: %3")
                                       .arg(column)
                                       .arg(groupId)
                                       .arg(query.lastError().text())
                                       .toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return std::nullopt;
    }
    if (query.value(0).isNull()) {
        return std::nullopt;
    }
    return query.value(0).toDouble();
}

QStringList featureRows(QSqlDatabase &db)
{
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral(
            "SELECT content_group_id, tempo_bpm, loudness_lufs, onset_rate_hz, energy, version "
            "FROM features ORDER BY content_group_id"))) {
        const QByteArray message = query.lastError().text().toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return {};
    }
    QStringList rows;
    while (query.next()) {
        QStringList columns;
        for (int index = 0; index < 6; ++index) {
            columns << (query.value(index).isNull() ? QStringLiteral("NULL") : query.value(index).toString());
        }
        rows << columns.join(QLatin1Char('|'));
    }
    return rows;
}

int fileRowCount(const QString &featuresPath)
{
    QString connectionName;
    int count = 0;
    {
        QSqlDatabase db = openReadOnly(featuresPath, &connectionName);
        if (!db.open()) {
            const QByteArray message = db.lastError().text().toUtf8();
            QTest::qFail(message.constData(), __FILE__, __LINE__);
        } else {
            {
                QSqlQuery query(db);
                if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM files")) || !query.next()) {
                    const QByteArray message = query.lastError().text().toUtf8();
                    QTest::qFail(message.constData(), __FILE__, __LINE__);
                } else {
                    count = query.value(0).toInt();
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connectionName);
    return count;
}

// Every identity and per-file scalar row of a store, one line each, values
// in their stored text form.
QStringList storeSnapshot(const QString &featuresPath)
{
    QStringList rows;
    QString connectionName;
    {
        QSqlDatabase db = openReadOnly(featuresPath, &connectionName);
        if (!db.open()) {
            const QByteArray message = db.lastError().text().toUtf8();
            QTest::qFail(message.constData(), __FILE__, __LINE__);
        } else {
            const QStringList queries{
                QStringLiteral("SELECT path, duration_ms, decode_hash, "
                               "CASE WHEN chromaprint_fp IS NULL THEN NULL ELSE hex(chromaprint_fp) END, status "
                               "FROM files ORDER BY path"),
                QStringLiteral("SELECT path, tempo_bpm, loudness_lufs, loudness_std_db, "
                               "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
                               "zero_crossing_rate, onset_rate_hz, energy, version "
                               "FROM file_features ORDER BY path"),
            };
            for (const QString &sql : queries) {
                QSqlQuery query(db);
                if (!query.exec(sql)) {
                    const QByteArray message = query.lastError().text().toUtf8();
                    QTest::qFail(message.constData(), __FILE__, __LINE__);
                    break;
                }
                while (query.next()) {
                    QStringList columns;
                    for (int index = 0; index < query.record().count(); ++index) {
                        columns << (query.value(index).isNull()
                                        ? QStringLiteral("NULL")
                                        : query.value(index).toString());
                    }
                    rows << columns.join(QLatin1Char('|'));
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(connectionName);
    return rows;
}

double ffmpegIntegratedLufs(const QString &path)
{
    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    QString error;
    const QStringList args{
        QStringLiteral("-hide_banner"),
        QStringLiteral("-nostats"),
        QStringLiteral("-i"),
        path,
        QStringLiteral("-vn"),
        QStringLiteral("-af"),
        QStringLiteral("aresample=22050,ebur128"),
        QStringLiteral("-f"),
        QStringLiteral("null"),
        QStringLiteral("-"),
    };
    if (!runProcess(QStringLiteral("ffmpeg"), args, &stdoutBytes, &stderrBytes, &error)) {
        const QByteArray message = (error.isEmpty() ? QString::fromUtf8(stderrBytes) : error).toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return std::numeric_limits<double>::quiet_NaN();
    }
    Q_UNUSED(stdoutBytes);

    const QString log = QString::fromUtf8(stderrBytes);
    const QRegularExpression integrated(QStringLiteral("\\bI:\\s*(-?\\d+(?:\\.\\d+)?)\\s+LUFS"));
    QRegularExpressionMatchIterator it = integrated.globalMatch(log);
    std::optional<double> last;
    while (it.hasNext()) {
        last = it.next().captured(1).toDouble();
    }
    if (!last.has_value()) {
        const QByteArray message = QStringLiteral("could not parse ebur128 output:\n%1").arg(log).toUtf8();
        QTest::qFail(message.constData(), __FILE__, __LINE__);
        return std::numeric_limits<double>::quiet_NaN();
    }
    return *last;
}

} // namespace

void IndexerScanTest::generatedFixtureMatrixWritesSchemaV5Features()
{
    requireTool(QStringLiteral("ffmpeg"));
    requireTool(QStringLiteral("fpcalc"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));

    const QString sineFlac = audioDir.filePath(QStringLiteral("sine.flac"));
    const QString sineWav = audioDir.filePath(QStringLiteral("sine.wav"));
    const QString sineMp3 = audioDir.filePath(QStringLiteral("sine.mp3"));
    const QString padded = audioDir.filePath(QStringLiteral("padded.flac"));
    const QString click120 = audioDir.filePath(QStringLiteral("click-120.wav"));
    const QString click90 = audioDir.filePath(QStringLiteral("click-90.wav"));
    const QString pink = audioDir.filePath(QStringLiteral("pink.wav"));
    const QString silence = audioDir.filePath(QStringLiteral("near-silence.wav"));

    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=440:duration=30:sample_rate=44100"), sineFlac});
    ffmpeg({QStringLiteral("-i"), sineFlac, sineWav});
    ffmpeg({QStringLiteral("-i"), sineFlac, QStringLiteral("-b:a"), QStringLiteral("128k"), sineMp3});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=440:duration=33:sample_rate=44100"), padded});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=30:sample_rate=44100"),
            click120});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("aevalsrc=(lt(mod(t\\,0.6666667)\\,0.002))*0.9:duration=33:sample_rate=44100"),
            click90});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100"), pink});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=440:duration=12:sample_rate=44100"),
            QStringLiteral("-af"), QStringLiteral("volume=0.0001"), silence});

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {sineFlac, sineWav, sineMp3, padded, click120, click90, pink, silence});

    QByteArray progressStderr;
    const QJsonObject first = runIndexer({
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--jobs"),
        QStringLiteral("2"),
        QStringLiteral("--progress=jsonl"),
    }, &progressStderr);
    const QString progressLog = QString::fromUtf8(progressStderr);
    QVERIFY2(progressLog.contains(QStringLiteral("\"event\":\"progress\"")),
             qPrintable(progressLog));
    const qsizetype groupingIndex = progressLog.indexOf(QStringLiteral("\"phase\":\"grouping\""));
    const qsizetype featuresIndex = progressLog.indexOf(QStringLiteral("\"phase\":\"features\""));
    QVERIFY2(groupingIndex >= 0, qPrintable(progressLog));
    QVERIFY2(featuresIndex > groupingIndex, qPrintable(progressLog));
    const QString afterFeatures = progressLog.mid(featuresIndex);
    QVERIFY2(afterFeatures.contains(QStringLiteral("\"completed\":0"))
                 && afterFeatures.contains(QStringLiteral("\"phase\":\"scalar-features\"")),
             qPrintable(afterFeatures));
    QVERIFY(first.contains(QStringLiteral("feature_groups_processed")));
    QVERIFY(first.contains(QStringLiteral("features_written")));
    QVERIFY(first.contains(QStringLiteral("feature_groups_failed")));
    QVERIFY(first.value(QStringLiteral("features_written")).toInt() >= 6);
    QCOMPARE(first.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(first.value(QStringLiteral("schema_version")).toInt(), 5);
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), 8);
    QCOMPARE(first.value(QStringLiteral("skipped")).toInt(), 0);
    QCOMPARE(first.value(QStringLiteral("failed")).toInt(), 0);
    QCOMPARE(first.value(QStringLiteral("dsp_version")).toString(), QString::fromLatin1(Dsp::kDspVersion));
    QVERIFY(first.contains(QStringLiteral("elapsed_secs")));
    const QJsonObject timings = first.value(QStringLiteral("timings")).toObject();
    for (const QString &stage : {QStringLiteral("decode"), QStringLiteral("hash"), QStringLiteral("dsp"), QStringLiteral("fp")}) {
        const QJsonObject stats = timings.value(stage).toObject();
        QVERIFY2(stats.contains(QStringLiteral("total_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("mean_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("p50_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("p95_ms")), qPrintable(stage));
    }
    const QJsonObject featureFillTimings = first.value(QStringLiteral("feature_fill_timings")).toObject();
    for (const QString &stage : {QStringLiteral("decode"), QStringLiteral("dsp")}) {
        const QJsonObject stats = featureFillTimings.value(stage).toObject();
        QVERIFY2(stats.contains(QStringLiteral("total_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("mean_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("p50_ms")), qPrintable(stage));
        QVERIFY2(stats.contains(QStringLiteral("p95_ms")), qPrintable(stage));
    }
    QVERIFY(first.value(QStringLiteral("featured_groups")).toInt() >= 6);
    QCOMPARE(first.value(QStringLiteral("featured_fresh")).toInt(),
             first.value(QStringLiteral("featured_groups")).toInt());
    QCOMPARE(first.value(QStringLiteral("featured_stale")).toInt(), 0);

    QString connectionName;
    QSqlDatabase db = openReadOnly(features, &connectionName);
    QVERIFY(db.open());

    // PF-1 contract: every successful file analysis persists its scalar
    // result immediately, not only whichever paths later become group
    // representatives. Optional scalar fields remain SQL NULL and the row
    // itself is still a fresh, final result.
    {
        QSqlQuery fileFeatureCount(db);
        fileFeatureCount.prepare(QStringLiteral(
            "SELECT COUNT(*), SUM(version = ?) FROM file_features"));
        fileFeatureCount.addBindValue(QString::fromLatin1(Dsp::kDspVersion));
        QVERIFY(fileFeatureCount.exec());
        QVERIFY(fileFeatureCount.next());
        QCOMPARE(fileFeatureCount.value(0).toInt(), 8);
        QCOMPARE(fileFeatureCount.value(1).toInt(), 8);

        QSqlQuery silentFileFeatures(db);
        silentFileFeatures.prepare(QStringLiteral(
            "SELECT tempo_bpm, loudness_lufs, energy, version "
            "FROM file_features WHERE path = ?"));
        silentFileFeatures.addBindValue(silence);
        QVERIFY(silentFileFeatures.exec());
        QVERIFY(silentFileFeatures.next());
        QVERIFY(silentFileFeatures.value(0).isNull());
        QVERIFY(silentFileFeatures.value(1).isNull());
        QVERIFY(silentFileFeatures.value(2).isNull());
        QCOMPARE(silentFileFeatures.value(3).toString(), QString::fromLatin1(Dsp::kDspVersion));
    }

    for (const QString &file : {sineFlac, sineWav, sineMp3, padded, click120, click90, pink, silence}) {
        const QByteArray indexed = chromaprintFor(db, file);
        const QByteArray fpcalc = fpcalcFingerprint(file);
        const auto indexedValues = decodeFingerprint(indexed);
        const auto fpcalcValues = decodeFingerprint(fpcalc);
        QVERIFY2(!indexedValues.empty(), qPrintable(file));
        QVERIFY2(!fpcalcValues.empty(), qPrintable(file));
        const double lengthRatio = static_cast<double>(indexedValues.size()) / static_cast<double>(fpcalcValues.size());
        QVERIFY2(lengthRatio >= 0.9 && lengthRatio <= 1.1,
                 qPrintable(QStringLiteral("%1 fingerprint length ratio %2").arg(file).arg(lengthRatio)));
        const double ber = bestBitErrorRate(indexed, fpcalc);
        QVERIFY2(ber < kFingerprintBerGate,
                 qPrintable(QStringLiteral("%1 BER %2").arg(file).arg(ber)));
    }

    const qint64 sineGroup = groupFor(db, sineFlac);
    QCOMPARE(groupFor(db, sineWav), sineGroup);
    QCOMPARE(groupFor(db, sineMp3), sineGroup);
    QVERIFY(groupFor(db, padded) != sineGroup);
    QCOMPARE(decodeHashFor(db, sineFlac), decodeHashFor(db, sineWav));

    const qint64 click120Group = groupFor(db, click120);
    const qint64 click90Group = groupFor(db, click90);
    const std::optional<double> tempo120 = optionalFeature(db, click120Group, QStringLiteral("tempo_bpm"));
    const std::optional<double> tempo90 = optionalFeature(db, click90Group, QStringLiteral("tempo_bpm"));
    QVERIFY(tempo120.has_value());
    QVERIFY(tempo90.has_value());
    QVERIFY2(std::abs(*tempo120 - 120.0) <= 3.0,
             qPrintable(QStringLiteral("120 BPM fixture estimated %1").arg(*tempo120)));
    QVERIFY2(std::abs(*tempo90 - 90.0) <= 3.0,
             qPrintable(QStringLiteral("90 BPM fixture estimated %1").arg(*tempo90)));

    const std::optional<double> onset120 = optionalFeature(db, click120Group, QStringLiteral("onset_rate_hz"));
    QVERIFY(onset120.has_value());
    QVERIFY2(std::abs(*onset120 - 2.0) <= 0.4,
             qPrintable(QStringLiteral("120 BPM onset rate estimated %1").arg(*onset120)));

    const qint64 pinkGroup = groupFor(db, pink);
    const std::optional<double> indexedPinkLufs = optionalFeature(db, pinkGroup, QStringLiteral("loudness_lufs"));
    QVERIFY(indexedPinkLufs.has_value());
    const double measuredPinkLufs = ffmpegIntegratedLufs(pink);
    QVERIFY2(std::abs(*indexedPinkLufs - measuredPinkLufs) <= 0.5,
             qPrintable(QStringLiteral("indexed %1 LUFS, ffmpeg ebur128 %2 LUFS")
                            .arg(*indexedPinkLufs)
                            .arg(measuredPinkLufs)));

    const qint64 silenceGroup = groupFor(db, silence);
    QVERIFY(!optionalFeature(db, silenceGroup, QStringLiteral("tempo_bpm")).has_value());
    QVERIFY(!optionalFeature(db, silenceGroup, QStringLiteral("loudness_lufs")).has_value());
    QVERIFY(!optionalFeature(db, silenceGroup, QStringLiteral("energy")).has_value());

    const QStringList beforeRows = featureRows(db);
    db.close();
    QSqlDatabase::removeDatabase(connectionName);

    const QJsonObject second = runIndexer({
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--jobs"),
        QStringLiteral("2"),
        QStringLiteral("--json"),
    });
    QCOMPARE(second.value(QStringLiteral("scanned")).toInt(), 0);
    QCOMPARE(second.value(QStringLiteral("skipped")).toInt(), 8);

    connectionName.clear();
    db = openReadOnly(features, &connectionName);
    QVERIFY(db.open());
    QCOMPARE(featureRows(db), beforeRows);
    db.close();
    QSqlDatabase::removeDatabase(connectionName);

    const QJsonObject status = runIndexer({
        QStringLiteral("status"),
        QStringLiteral("--features"),
        features,
        QStringLiteral("--json"),
    });
    QCOMPARE(status.value(QStringLiteral("schema_version")).toInt(), 5);
    QCOMPARE(status.value(QStringLiteral("dsp_version")).toString(), QString::fromLatin1(Dsp::kDspVersion));
    QCOMPARE(status.value(QStringLiteral("files")).toInt(), 8);
    QCOMPARE(status.value(QStringLiteral("statuses")).toObject().value(QStringLiteral("ok")).toInt(), 8);
    QCOMPARE(status.value(QStringLiteral("featured_groups")).toInt(),
             first.value(QStringLiteral("featured_groups")).toInt());
    QCOMPARE(status.value(QStringLiteral("featured_fresh")).toInt(),
             status.value(QStringLiteral("featured_groups")).toInt());
    QCOMPARE(status.value(QStringLiteral("featured_stale")).toInt(), 0);
}

void IndexerScanTest::groupIdsStayStableWhenLibraryGrows()
{
    requireTool(QStringLiteral("ffmpeg"));
    requireTool(QStringLiteral("fpcalc"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));

    // The file added later sorts alphabetically FIRST: under renumber-style
    // regrouping it would claim id 1 and shift every existing group.
    const QString tone = audioDir.filePath(QStringLiteral("m-tone.flac"));
    const QString click = audioDir.filePath(QStringLiteral("z-click.wav"));
    const QString added = audioDir.filePath(QStringLiteral("aaa-noise.wav"));

    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=550:duration=12:sample_rate=44100"), tone});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=15:sample_rate=44100"),
            click});

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {tone, click});

    const QStringList scanArgs{
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--json"),
    };
    runIndexer(scanArgs);

    {
        const QString connectionName = QStringLiteral("indexer-scan-fpcalc-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            replaceStoredFingerprint(db, tone, fpcalcFingerprint(tone));
            replaceStoredFingerprint(db, click, fpcalcFingerprint(click));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    qint64 toneGroup = -1;
    qint64 clickGroup = -1;
    QStringList toneFeatureBefore;
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        toneGroup = groupFor(db, tone);
        clickGroup = groupFor(db, click);
        QVERIFY(toneGroup != clickGroup);
        for (const QString &row : featureRows(db)) {
            if (row.startsWith(QStringLiteral("%1|").arg(toneGroup))) {
                toneFeatureBefore << row;
            }
        }
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
    QCOMPARE(toneFeatureBefore.size(), 1);

    // Plant embedder-owned rows the way tools/features-clap writes them; a
    // regroup must never orphan or misassociate these while their content
    // still exists.
    {
        const QString connectionName = QStringLiteral("indexer-scan-embed-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery query(db);
            QString error;
            QVERIFY2(execSql(query, QStringLiteral(
                                       "CREATE TABLE IF NOT EXISTS embeddings("
                                       " content_group_id INTEGER PRIMARY KEY,"
                                       " model TEXT NOT NULL, version TEXT NOT NULL,"
                                       " dim INTEGER NOT NULL, vector BLOB NOT NULL)"),
                             &error),
                     qPrintable(error));
            QVERIFY2(execSql(query, QStringLiteral(
                                       "CREATE TABLE IF NOT EXISTS track_neighbors("
                                       " content_group_id INTEGER NOT NULL,"
                                       " neighbor_group_id INTEGER NOT NULL,"
                                       " rank INTEGER NOT NULL, cosine REAL NOT NULL,"
                                       " PRIMARY KEY(content_group_id, rank))"),
                             &error),
                     qPrintable(error));
            QSqlQuery insert(db);
            QVERIFY2(execSql(query, QStringLiteral(
                                       "INSERT INTO semantic_generations("
                                       "capability, model, checkpoint_sha256, feature_revision, vector_dim,"
                                       " created_at, active) VALUES('clap', 'test-model', 'test-sha', 'v1', 2, 1, 1)"),
                             &error), qPrintable(error));
            const qint64 generationId = query.lastInsertId().toLongLong();
            insert.prepare(QStringLiteral(
                "INSERT INTO embeddings(content_group_id, generation_id, dim, vector)"
                " VALUES(?, ?, 2, x'0000803f00000000')"));
            insert.addBindValue(toneGroup);
            insert.addBindValue(generationId);
            QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
            QSqlQuery neighbor(db);
            neighbor.prepare(QStringLiteral(
                "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine,"
                " generation_id, algorithm_revision, top_k)"
                " VALUES(?, ?, 1, 0.5, ?, 'cosine-blockwise-v1', 1)"));
            neighbor.addBindValue(toneGroup);
            neighbor.addBindValue(clickGroup);
            neighbor.addBindValue(generationId);
            QVERIFY2(neighbor.exec(), qPrintable(neighbor.lastError().text()));
            // A one-file addition must not rebuild/delete stable components.
            // The full-regroup path deletes every group before reinserting it;
            // this trigger makes that accidental fallback a hard failure.
            QVERIFY2(execSql(query, QStringLiteral(
                "CREATE TRIGGER preserve_existing_groups BEFORE DELETE ON content_groups "
                "WHEN OLD.id IN (%1, %2) "
                "BEGIN SELECT RAISE(ABORT, 'stable group was rebuilt'); END")
                .arg(toneGroup)
                .arg(clickGroup), &error), qPrintable(error));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100"),
            added});
    {
        const QString connectionName = QStringLiteral("indexer-scan-grow-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(library);
            QVERIFY(db.open());
            const QPair<qint64, qint64> stats = fileStats(added);
            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
                "VALUES(?, ?, ?, 210000, 0)"));
            insert.addBindValue(added);
            insert.addBindValue(stats.first);
            insert.addBindValue(stats.second);
            QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    const QJsonObject grown = runIndexer(scanArgs);
    QCOMPARE(grown.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(grown.value(QStringLiteral("skipped")).toInt(), 2);

    QString connectionName;
    QSqlDatabase db = openReadOnly(features, &connectionName);
    QVERIFY(db.open());

    QCOMPARE(groupFor(db, tone), toneGroup);
    QCOMPARE(groupFor(db, click), clickGroup);
    const qint64 addedGroup = groupFor(db, added);
    QVERIFY(addedGroup != toneGroup && addedGroup != clickGroup);

    QStringList toneFeatureAfter;
    for (const QString &row : featureRows(db)) {
        if (row.startsWith(QStringLiteral("%1|").arg(toneGroup))) {
            toneFeatureAfter << row;
        }
    }
    QCOMPARE(toneFeatureAfter, toneFeatureBefore);

    QSqlQuery embedding(db);
    embedding.prepare(QStringLiteral(
        "SELECT g.model FROM embeddings e JOIN semantic_generations g ON g.id = e.generation_id"
        " WHERE e.content_group_id = ?"));
    embedding.addBindValue(toneGroup);
    QVERIFY2(embedding.exec() && embedding.next(), "planted embedding lost its group");
    QCOMPARE(embedding.value(0).toString(), QStringLiteral("test-model"));

    QSqlQuery neighbor(db);
    neighbor.prepare(QStringLiteral(
        "SELECT neighbor_group_id FROM track_neighbors WHERE content_group_id = ?"));
    neighbor.addBindValue(toneGroup);
    QVERIFY2(neighbor.exec() && neighbor.next(), "planted neighbor row lost its group");
    QCOMPARE(neighbor.value(0).toLongLong(), clickGroup);

    db.close();
    QSqlDatabase::removeDatabase(connectionName);
}

void IndexerScanTest::incrementalRegroupSplitsAndMergesAffectedGroup()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));
    const QString original = audioDir.filePath(QStringLiteral("a-original.flac"));
    const QString copy = audioDir.filePath(QStringLiteral("b-copy.flac"));
    const QString stable = audioDir.filePath(QStringLiteral("z-stable.flac"));

    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=440:duration=8:sample_rate=44100"), original});
    QVERIFY(QFile::copy(original, copy));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=11:amplitude=0.2:sample_rate=44100:seed=77"),
            stable});

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {original, copy, stable});
    const QStringList scanArgs{
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--jobs"),
        QStringLiteral("1"), QStringLiteral("--json"),
    };
    runIndexer(scanArgs);

    qint64 originalGroup = -1;
    qint64 stableGroup = -1;
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        originalGroup = groupFor(db, original);
        QCOMPARE(groupFor(db, copy), originalGroup);
        stableGroup = groupFor(db, stable);
        QVERIFY(stableGroup != originalGroup);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }

    // Protect the unrelated component: incremental split/merge may delete an
    // affected id that becomes orphaned, but it must never rebuild this one.
    {
        const QString connectionName = QStringLiteral("incremental-trigger-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery trigger(db);
            QVERIFY(trigger.exec(QStringLiteral(
                "CREATE TRIGGER preserve_stable_group BEFORE DELETE ON content_groups "
                "WHEN OLD.id=%1 BEGIN SELECT RAISE(ABORT, 'stable group was rebuilt'); END")
                .arg(stableGroup)));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    const auto markChanged = [&](const QString &path) {
        const QString connectionName = QStringLiteral("incremental-library-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(library);
            QVERIFY(db.open());
            QSqlQuery update(db);
            update.prepare(QStringLiteral(
                "UPDATE tracks SET file_mtime=file_mtime+1, file_size=? WHERE path=?"));
            update.addBindValue(QFileInfo(path).size());
            update.addBindValue(path);
            QVERIFY(update.exec());
            QCOMPARE(update.numRowsAffected(), 1);
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    };

    // Changing one member can split a previously transitive component. The
    // untouched member keeps the stable id; the changed path gets a fresh id.
    QVERIFY(QFile::remove(copy));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=white:duration=13:amplitude=0.2:sample_rate=44100:seed=91"),
            copy});
    markChanged(copy);
    const QJsonObject split = runIndexer(scanArgs);
    QCOMPARE(split.value(QStringLiteral("scanned")).toInt(), 1);

    qint64 splitGroup = -1;
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QCOMPARE(groupFor(db, original), originalGroup);
        splitGroup = groupFor(db, copy);
        QVERIFY(splitGroup != originalGroup);
        QCOMPARE(groupFor(db, stable), stableGroup);
        QCOMPARE(split.value(QStringLiteral("groups")).toInt(), 3);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }

    // Restoring exact decoded identity merges only the two affected groups;
    // the smaller surviving old id wins and the transient split id is swept.
    QVERIFY(QFile::remove(copy));
    QVERIFY(QFile::copy(original, copy));
    markChanged(copy);
    const QJsonObject merged = runIndexer(scanArgs);
    QCOMPARE(merged.value(QStringLiteral("scanned")).toInt(), 1);
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QCOMPARE(groupFor(db, original), originalGroup);
        QCOMPARE(groupFor(db, copy), originalGroup);
        QCOMPARE(groupFor(db, stable), stableGroup);
        QCOMPARE(merged.value(QStringLiteral("groups")).toInt(), 2);
        QSqlQuery transient(db);
        transient.prepare(QStringLiteral("SELECT COUNT(*) FROM content_groups WHERE id=?"));
        transient.addBindValue(splitGroup);
        QVERIFY(transient.exec());
        QVERIFY(transient.next());
        QCOMPARE(transient.value(0).toInt(), 0);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
}

void IndexerScanTest::contentGroupLookupIsIndexed()
{
    // Resolving one radio pick asks which files share its content group. Without
    // an index that question is a full scan of `files`, which is what made
    // putting a pick in the queue cost more than choosing it. No audio is
    // needed: this is about the schema a refresh leaves behind.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {});

    runIndexer({QStringLiteral("refresh"), QStringLiteral("--library"), library,
                QStringLiteral("--features"), features, QStringLiteral("--progress=jsonl")});

    QString connectionName;
    {
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QSqlQuery plan(db);
        QVERIFY(plan.exec(QStringLiteral(
            "EXPLAIN QUERY PLAN SELECT path FROM files WHERE content_group_id = 1 ORDER BY path")));
        QVERIFY(plan.next());
        const QString detail = plan.value(3).toString();
        // The planner names the index it chose; a scan says SCAN instead.
        QVERIFY2(detail.contains(QStringLiteral("idx_files_content_group")), qPrintable(detail));
        db.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
}

void IndexerScanTest::powerOptionsReportEffectiveJobs()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const int cores = static_cast<int>(std::max<std::size_t>(1, std::thread::hardware_concurrency()));
    struct Case {
        QString power;
        QStringList extra;
        int expectedJobs;
    };
    const QVector<Case> cases{
        {QStringLiteral("background"), {}, std::max(1, cores / 4)},
        {QStringLiteral("balanced"), {}, std::max(2, cores / 2)},
        {QStringLiteral("turbo"), {}, cores},
        {QStringLiteral("background"), {QStringLiteral("--jobs"), QStringLiteral("3")}, 3},
    };

    for (const Case &item : cases) {
        QStringList args{
            QStringLiteral("refresh"),
            QStringLiteral("--stage"),
            QStringLiteral("features"),
            QStringLiteral("--features"),
            dir.filePath(QStringLiteral("%1.sqlite").arg(item.power + item.extra.join(QString()))),
            QStringLiteral("--power"),
            item.power,
            QStringLiteral("--json"),
        };
        args.append(item.extra);
        const QJsonObject result = runIndexer(args);
        QCOMPARE(result.value(QStringLiteral("power")).toString(), item.power);
        QCOMPARE(result.value(QStringLiteral("jobs")).toInt(), item.expectedJobs);
    }
}

void IndexerScanTest::cancelPersistsCompletedRowsAndRerunSkipsThem()
{
    requireTool(QStringLiteral("ffmpeg"));
    requireTool(QStringLiteral("fpcalc"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));

    constexpr int kFiles = 4;
    constexpr int kCompleted = kFiles - 1;
    const auto tone = [](int index) {
        return QStringLiteral("sine=frequency=%1:duration=10:sample_rate=44100").arg(330 + index * 70);
    };
    QStringList files;
    for (int index = 0; index < kFiles; ++index) {
        files << audioDir.filePath(QStringLiteral("cancel-%1.wav").arg(index));
    }
    for (int index = 0; index < kCompleted; ++index) {
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), tone(index), files.at(index)});
    }
    // The last file in path order is a FIFO nobody writes: the single worker
    // stalls opening it once the others complete, so the cancel always lands
    // mid-scan with exactly kCompleted analyzed files, however loaded the host.
    const QString stalled = files.last();
    QCOMPARE(::mkfifo(QFile::encodeName(stalled).constData(), 0600), 0);

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, files);

    // An explicit state path and --no-semantic keep the invoking user's
    // settings from adding a provider phase or staging readers to the run.
    const QStringList scanArgs{
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--state"),
        dir.filePath(QStringLiteral("state.sqlite")),
        QStringLiteral("--no-semantic"),
        QStringLiteral("--jobs"),
        QStringLiteral("1"),
        QStringLiteral("--progress=jsonl"),
    };

    QProcess process;
    // Runs before the QProcess destructor kills an indexer a failed check left
    // running: opening the FIFO for writing hands its ffmpeg child EOF instead
    // of leaving it blocked forever on a FIFO nobody will open.
    const auto releaseStalledDecode = qScopeGuard([&stalled]() {
        const int fd = ::open(QFile::encodeName(stalled).constData(), O_WRONLY | O_NONBLOCK);
        if (fd >= 0) {
            ::close(fd);
        }
    });
    process.setReadChannel(QProcess::StandardError);
    process.start(muzaitenIndexPath(), QStringList{QStringLiteral("features")} + scanArgs
        + QStringList{QStringLiteral("--verbose")});
    QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));

    // --verbose reports each analyzed file on stderr as it is recorded.
    QByteArray progressBytes;
    QByteArray verboseBytes;
    const auto completedFiles = [&]() {
        int count = 0;
        for (int index = 0; index < kCompleted; ++index) {
            if (verboseBytes.contains(QFile::encodeName(files.at(index)) + '\n')) {
                ++count;
            }
        }
        return count;
    };
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 120000 && process.state() != QProcess::NotRunning
           && completedFiles() < kCompleted) {
        process.waitForReadyRead(1000);
        verboseBytes.append(process.readAllStandardError());
        progressBytes.append(process.readAllStandardOutput());
    }
    QVERIFY2(completedFiles() == kCompleted, qPrintable(QString::fromUtf8(verboseBytes + progressBytes)));

    process.terminate();
    QVERIFY2(process.waitForFinished(120000), qPrintable(process.errorString()));
    progressBytes.append(process.readAllStandardOutput());
    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 130);

    const QJsonObject canceled = parseJsonlResult(progressBytes);
    QVERIFY2(canceled.value(QStringLiteral("canceled")).toBool(), progressBytes.constData());
    QCOMPARE(canceled.value(QStringLiteral("scanned")).toInt(), kCompleted);
    const int persisted = fileRowCount(features);
    QCOMPARE(persisted, kCompleted);

    QVERIFY(QFile::remove(stalled));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), tone(kCompleted), stalled});
    const QJsonObject rerun = runIndexer(scanArgs);
    QCOMPARE(rerun.value(QStringLiteral("canceled")).toBool(), false);
    QCOMPARE(rerun.value(QStringLiteral("skipped")).toInt(), persisted);
    QCOMPARE(rerun.value(QStringLiteral("scanned")).toInt(), files.size() - persisted);
}

void IndexerScanTest::incrementalRescanPreservesFeatureRows()
{
    requireTool(QStringLiteral("ffmpeg"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));

    // Synthetic steady signals produce chromaprints degenerate enough to
    // BER-match each other (even 440 vs 660 sines), so distinct durations
    // beyond the ±2 s grouping bucket are what guarantee separate groups.
    const QString toneA = audioDir.filePath(QStringLiteral("tone-a.wav"));
    const QString toneB = audioDir.filePath(QStringLiteral("tone-b.wav"));
    const QString added = audioDir.filePath(QStringLiteral("tone-added.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=440:duration=10:sample_rate=44100"), toneA});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("sine=frequency=660:duration=15:sample_rate=44100"), toneB});

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {toneA, toneB});

    const QStringList scanArgs{
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--json"),
    };
    const QJsonObject first = runIndexer(scanArgs);
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), 2);

    qint64 toneAGroup = -1;
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        toneAGroup = groupFor(db, toneA);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }

    // Plant a sentinel in toneA's feature row: incremental rescans must keep
    // the row (freshness is keyed on the dsp version), not wipe + recompute.
    {
        const QString connectionName = QStringLiteral("indexer-scan-sentinel-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery update(db);
            update.prepare(QStringLiteral("UPDATE features SET tempo_bpm = 999.5 WHERE content_group_id = ?"));
            update.addBindValue(toneAGroup);
            QVERIFY2(update.exec(), qPrintable(update.lastError().text()));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=20:amplitude=0.2:sample_rate=44100"), added});
    {
        const QString connectionName = QStringLiteral("indexer-scan-grow-%1")
                                           .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(library);
            QVERIFY(db.open());
            const QPair<qint64, qint64> stats = fileStats(added);
            QSqlQuery insert(db);
            insert.prepare(QStringLiteral(
                "INSERT INTO tracks(path, file_mtime, file_size, duration_ms, missing) "
                "VALUES(?, ?, ?, 210000, 0)"));
            insert.addBindValue(added);
            insert.addBindValue(stats.first);
            insert.addBindValue(stats.second);
            QVERIFY2(insert.exec(), qPrintable(insert.lastError().text()));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    const QJsonObject second = runIndexer(scanArgs);
    QCOMPARE(second.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(second.value(QStringLiteral("skipped")).toInt(), 2);

    const QJsonObject third = runIndexer(scanArgs);
    QCOMPARE(third.value(QStringLiteral("scanned")).toInt(), 0);

    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        const std::optional<double> tempo = optionalFeature(db, toneAGroup, QStringLiteral("tempo_bpm"));
        QVERIFY2(tempo.has_value(), "sentinel feature row was wiped by a rescan");
        QCOMPARE(*tempo, 999.5);
        const qint64 addedGroup = groupFor(db, added);
        QVERIFY(addedGroup != toneAGroup);
        QSqlQuery count(db);
        QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM features")));
        QVERIFY(count.next());
        QCOMPARE(count.value(0).toInt(), 3);
        // The no-op third run must not clobber the incremental run's summary.
        QSqlQuery meta(db);
        QVERIFY(meta.exec(QStringLiteral("SELECT value FROM meta WHERE key = 'last_scan_scanned'")));
        QVERIFY(meta.next());
        QCOMPARE(meta.value(0).toString(), QStringLiteral("1"));
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
}

void IndexerScanTest::featurePhaseProgressAndStaleDenom()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString audioDirPath = dir.filePath(QStringLiteral("audio"));
    QVERIFY(QDir().mkpath(audioDirPath));
    const QDir audioDir(audioDirPath);

    // Distinct duration + timbre so content grouping yields enough separate groups.
    const QStringList sources{
        QStringLiteral("aevalsrc=(lt(mod(t\\,0.5)\\,0.002))*0.9:duration=6:sample_rate=44100"),
        QStringLiteral("aevalsrc=(lt(mod(t\\,0.6666667)\\,0.002))*0.9:duration=8:sample_rate=44100"),
        QStringLiteral("aevalsrc=(lt(mod(t\\,0.4)\\,0.002))*0.9:duration=10:sample_rate=44100"),
        QStringLiteral("anoisesrc=color=pink:duration=5:amplitude=0.2:sample_rate=44100:seed=41"),
        QStringLiteral("anoisesrc=color=brown:duration=9:amplitude=0.2:sample_rate=44100:seed=42"),
        QStringLiteral("sine=frequency=440:duration=7:sample_rate=44100"),
    };
    QStringList paths;
    for (int i = 0; i < sources.size(); ++i) {
        const QString path = audioDir.filePath(QStringLiteral("item%1.wav").arg(i));
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"), sources.at(i), path});
        paths.push_back(path);
    }

    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, paths);

    const QJsonObject first = runIndexer({
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--jobs"),
        QStringLiteral("1"),
        QStringLiteral("--json"),
    });
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), sources.size());
    QCOMPARE(first.value(QStringLiteral("canceled")).toBool(), false);

    QVector<qint64> groupIds;
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QVERIFY(query.exec(QStringLiteral("SELECT content_group_id FROM features ORDER BY content_group_id")));
        while (query.next()) {
            groupIds.push_back(query.value(0).toLongLong());
        }
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
    // Need missing + older + NULL + at least one fresh remaining.
    QVERIFY2(groupIds.size() >= 4,
             qPrintable(QStringLiteral("expected >=4 content groups, got %1").arg(groupIds.size())));
    const int totalGroups = static_cast<int>(groupIds.size());
    const int expectedStale = 3;

    {
        QString connectionName =
            QStringLiteral("feature-stale-mutate-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery del(db);
            del.prepare(QStringLiteral("DELETE FROM features WHERE content_group_id = ?"));
            del.addBindValue(groupIds.at(0));
            QVERIFY2(del.exec(), qPrintable(del.lastError().text()));

            QSqlQuery stale(db);
            stale.prepare(QStringLiteral("UPDATE features SET version = '0' WHERE content_group_id = ?"));
            stale.addBindValue(groupIds.at(1));
            QVERIFY2(stale.exec(), qPrintable(stale.lastError().text()));

            // Schema is NOT NULL; empty version is the null-ish stale stand-in
            // (true SQL NULL only appears via LEFT JOIN on a missing row).
            QSqlQuery emptyVersion(db);
            emptyVersion.prepare(QStringLiteral("UPDATE features SET version = '' WHERE content_group_id = ?"));
            emptyVersion.addBindValue(groupIds.at(2));
            QVERIFY2(emptyVersion.exec(), qPrintable(emptyVersion.lastError().text()));
            // Remaining groups stay current version → fresh, excluded from N
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    const QJsonObject staleStatus = runIndexer({
        QStringLiteral("status"),
        QStringLiteral("--features"),
        features,
        QStringLiteral("--json"),
    });
    QCOMPARE(staleStatus.value(QStringLiteral("featured_groups")).toInt(), totalGroups - 1);
    QCOMPARE(staleStatus.value(QStringLiteral("featured_fresh")).toInt(), totalGroups - expectedStale);
    QCOMPARE(staleStatus.value(QStringLiteral("featured_stale")).toInt(), expectedStale - 1);

    QByteArray progressStderr;
    const QJsonObject refresh = runIndexer({
        QStringLiteral("refresh"),
        QStringLiteral("--library"),
        library,
        QStringLiteral("--features"),
        features,
        QStringLiteral("--stage"),
        QStringLiteral("features"),
        QStringLiteral("--jobs"),
        QStringLiteral("2"),
        QStringLiteral("--progress=jsonl"),
    }, &progressStderr);
    const QString progressLog = QString::fromUtf8(progressStderr);
    const qsizetype featuresIndex = progressLog.indexOf(QStringLiteral("\"phase\":\"features\""));
    QVERIFY2(featuresIndex >= 0, qPrintable(progressLog));
    const QString afterFeatures = progressLog.mid(featuresIndex);
    QVERIFY2(afterFeatures.contains(QStringLiteral("\"completed\":0"))
                 && afterFeatures.contains(QStringLiteral("\"total\":%1").arg(expectedStale)),
             qPrintable(afterFeatures));
    QCOMPARE(refresh.value(QStringLiteral("feature_groups_processed")).toInt(), expectedStale);
    QCOMPARE(refresh.value(QStringLiteral("features_written")).toInt(), expectedStale);
    QCOMPARE(refresh.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(refresh.value(QStringLiteral("canceled")).toBool(), false);
    QCOMPARE(refresh.value(QStringLiteral("featured_fresh")).toInt(), totalGroups);
    QCOMPARE(refresh.value(QStringLiteral("featured_stale")).toInt(), 0);

    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QSqlQuery count(db);
        QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM features")));
        QVERIFY(count.next());
        QCOMPARE(count.value(0).toInt(), totalGroups);
        QSqlQuery versions(db);
        versions.prepare(QStringLiteral("SELECT COUNT(*) FROM features WHERE version = ?"));
        versions.addBindValue(QString::fromLatin1(Dsp::kDspVersion));
        QVERIFY(versions.exec());
        QVERIFY(versions.next());
        QCOMPARE(versions.value(0).toInt(), totalGroups);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
}

namespace {

constexpr int kCopyCancelItems = 4;

QString cancellationFixtureTemplate()
{
    const QString evidenceRoot = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    const QString root = evidenceRoot.isEmpty() ? QDir::tempPath() : evidenceRoot;
    return QDir(root).filePath(QStringLiteral("%1-%2-XXXXXX")
        .arg(QString::fromLatin1(QTest::currentTestFunction()),
             QString::fromLatin1(QTest::currentDataTag())));
}

void retainCancellationFixture(QTemporaryDir &dir)
{
    if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_EVIDENCE_DIR")) {
        dir.setAutoRemove(false);
        qInfo("Retained fixture: %s", qPrintable(dir.path()));
    }
}

void recordCancellationEvidence(const QTemporaryDir &dir, const QString &name,
                                const QByteArray &bytes)
{
    if (dir.autoRemove()) {
        return;
    }
    QFile file(dir.filePath(name));
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(bytes), bytes.size());
}

void snapshotCancellationStore(const QTemporaryDir &dir, const QString &name)
{
    if (!dir.autoRemove()) {
        QVERIFY(QFile::copy(dir.filePath(QStringLiteral("features.sqlite")), dir.filePath(name)));
    }
}

QStringList featureCopyArguments(const QTemporaryDir &dir, const QString &output)
{
    return {
        QStringLiteral("refresh"),
        QStringLiteral("--library"), dir.filePath(QStringLiteral("library.sqlite")),
        QStringLiteral("--features"), dir.filePath(QStringLiteral("features.sqlite")),
        QStringLiteral("--state"), dir.filePath(QStringLiteral("state.sqlite")),
        QStringLiteral("--stage"), QStringLiteral("features"),
        QStringLiteral("--jobs"), QStringLiteral("2"),
        QStringLiteral("--no-semantic"), output,
    };
}

void prepareFeatureCopyFixture(const QTemporaryDir &dir)
{
    const QString audioPath = dir.filePath(QStringLiteral("audio"));
    QVERIFY(QDir().mkpath(audioPath));
    QStringList paths;
    for (int index = 0; index < kCopyCancelItems; ++index) {
        const QString path = QDir(audioPath).filePath(QStringLiteral("copy-%1.wav").arg(index));
        // Duration buckets keep each synthetic tone in a distinct group.
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
                QStringLiteral("sine=frequency=%1:duration=%2:sample_rate=44100")
                    .arg(220 + index * 37).arg(20 + index * 3), path});
        paths.push_back(path);
    }
    createLibrary(dir.filePath(QStringLiteral("library.sqlite")), paths);
    QStringList setupArgs = featureCopyArguments(dir, QStringLiteral("--json"));
    setupArgs[setupArgs.indexOf(QStringLiteral("--stage")) + 1] = QStringLiteral("all");
    const QJsonObject setup = runIndexer(setupArgs);
    recordCancellationEvidence(dir, QStringLiteral("setup.json"), QJsonDocument(setup).toJson());
    QCOMPARE(setup.value(QStringLiteral("scanned")).toInt(), kCopyCancelItems);
    QCOMPARE(setup.value(QStringLiteral("featured_fresh")).toInt(), kCopyCancelItems);

    const QString connectionName = QStringLiteral("copy-cancel-%1")
        .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(dir.filePath(QStringLiteral("features.sqlite")));
        QVERIFY(db.open());
        QSqlQuery query(db);
        query.prepare(QStringLiteral(
            "SELECT COUNT(*) FROM (SELECT MIN(path) AS path FROM files "
            "WHERE status='ok' AND content_group_id IS NOT NULL GROUP BY content_group_id) reps "
            "JOIN file_features ff ON ff.path=reps.path WHERE ff.version=?"));
        query.addBindValue(QString::fromLatin1(Dsp::kDspVersion));
        QVERIFY(query.exec());
        QVERIFY(query.next());
        QCOMPARE(query.value(0).toInt(), kCopyCancelItems);
        QVERIFY(query.exec(QStringLiteral("UPDATE features SET version='0'")));
    }
    QSqlDatabase::removeDatabase(connectionName);
    // Missing source paths make a decode fallback fail, so success proves the
    // durable group writes came from the fresh per-file cache.
    QVERIFY(QDir().rename(audioPath, dir.filePath(QStringLiteral("input-audio"))));
    snapshotCancellationStore(dir, QStringLiteral("before.sqlite"));
}

void cancelAtCheckpoint(const QTemporaryDir &dir, const QByteArray &checkpoint,
                        const QString &output, QByteArray &stdoutBytes)
{
    QProcess process;
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("MUZAITEN_TEST_CHECKPOINT"), QString::fromLatin1(checkpoint));
    process.setProcessEnvironment(environment);
    process.setReadChannel(QProcess::StandardError);
    const QString fixture = QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("features_cancel_fixture"));
    process.start(fixture, featureCopyArguments(dir, output));
    QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));

    QByteArray stderrBytes;
    const QByteArray marker = "checkpoint " + checkpoint + '\n';
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000 && process.state() != QProcess::NotRunning
           && !stderrBytes.contains(marker)) {
        process.waitForReadyRead(100);
        stderrBytes += process.readAllStandardError();
    }
    stdoutBytes += process.readAllStandardOutput();
    if (!stderrBytes.contains(marker)) {
        recordCancellationEvidence(dir, QStringLiteral("cancel.stdout"), stdoutBytes);
        recordCancellationEvidence(dir, QStringLiteral("cancel.stderr"), stderrBytes);
        QFAIL(qPrintable(QString::fromUtf8(stderrBytes + stdoutBytes)));
    }
    process.terminate();
    const bool finished = process.waitForFinished(5000);
    stdoutBytes += process.readAllStandardOutput();
    stderrBytes += process.readAllStandardError();
    recordCancellationEvidence(dir, QStringLiteral("cancel.stdout"), stdoutBytes);
    recordCancellationEvidence(dir, QStringLiteral("cancel.stderr"), stderrBytes);
    QVERIFY2(finished, qPrintable(process.errorString()));
    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 130);
    snapshotCancellationStore(dir, QStringLiteral("canceled.sqlite"));
}

void checkFeatureInventory(const QTemporaryDir &dir, int freshCount, int staleCount)
{
    QString connectionName;
    {
        QSqlDatabase db = openReadOnly(dir.filePath(QStringLiteral("features.sqlite")), &connectionName);
        QVERIFY(db.open());
        QSqlQuery query(db);
        query.prepare(QStringLiteral("SELECT COUNT(*) FROM features WHERE version=?"));
        query.addBindValue(QString::fromLatin1(Dsp::kDspVersion));
        QVERIFY(query.exec());
        QVERIFY(query.next());
        QCOMPARE(query.value(0).toInt(), freshCount);
        QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM features WHERE version='0'")));
        QVERIFY(query.next());
        QCOMPARE(query.value(0).toInt(), staleCount);
    }
    QSqlDatabase::removeDatabase(connectionName);
}

void checkCancellationJsonl(const QByteArray &bytes, int completed)
{
    QString requestId;
    int terminalEvents = 0;
    int lastCompleted = -1;
    for (const QByteArray &line : bytes.trimmed().split('\n')) {
        const QJsonObject event = parseJsonObject(line);
        QCOMPARE(event.value(QStringLiteral("protocol_version")).toInt(), 1);
        const QString id = event.value(QStringLiteral("request_id")).toString();
        QVERIFY(!id.isEmpty());
        if (requestId.isEmpty()) {
            requestId = id;
        }
        QCOMPARE(id, requestId);
        // A result is terminal; diagnostics never enter the JSONL stream.
        QCOMPARE(terminalEvents, 0);
        const QString type = event.value(QStringLiteral("event")).toString();
        QVERIFY(type == QLatin1String("phase") || type == QLatin1String("progress")
                || type == QLatin1String("result"));
        if (type == QLatin1String("progress")) {
            QCOMPARE(event.value(QStringLiteral("phase")).toString(), QStringLiteral("scalar-features"));
            QCOMPARE(event.value(QStringLiteral("unit")).toString(), QStringLiteral("groups"));
            QCOMPARE(event.value(QStringLiteral("total")).toInt(), kCopyCancelItems);
            lastCompleted = event.value(QStringLiteral("completed")).toInt();
        } else if (type == QLatin1String("result")) {
            ++terminalEvents;
        }
    }
    QCOMPARE(terminalEvents, 1);
    QCOMPARE(lastCompleted, completed);
}

} // namespace

void IndexerScanTest::featurePhaseCancelPreservesWrittenRows()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));
    QTemporaryDir dir(cancellationFixtureTemplate());
    QVERIFY(dir.isValid());
    retainCancellationFixture(dir);
    prepareFeatureCopyFixture(dir);
    QVERIFY(!QTest::currentTestFailed());

    QByteArray progressBytes;
    cancelAtCheckpoint(dir, "feature-copy:1", QStringLiteral("--progress=jsonl"), progressBytes);
    QVERIFY(!QTest::currentTestFailed());
    checkCancellationJsonl(progressBytes, 1);
    const QJsonObject canceled = parseJsonlResult(progressBytes);
    QVERIFY2(canceled.value(QStringLiteral("canceled")).toBool(), progressBytes.constData());
    const int written = canceled.value(QStringLiteral("features_written")).toInt();
    QCOMPARE(written, 1);
    QVERIFY(written < kCopyCancelItems);
    QCOMPARE(canceled.value(QStringLiteral("feature_groups_processed")).toInt(), written);
    QCOMPARE(canceled.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(canceled.value(QStringLiteral("featured_fresh")).toInt(), written);
    QCOMPARE(canceled.value(QStringLiteral("featured_stale")).toInt(), kCopyCancelItems - written);
    checkFeatureInventory(dir, written, kCopyCancelItems - written);
    QVERIFY(!QTest::currentTestFailed());

    QByteArray resumeBytes;
    const QJsonObject resume = runIndexer(featureCopyArguments(dir, QStringLiteral("--progress=jsonl")),
                                         &resumeBytes);
    recordCancellationEvidence(dir, QStringLiteral("resume.jsonl"), resumeBytes);
    snapshotCancellationStore(dir, QStringLiteral("resumed.sqlite"));
    const QString resumeLog = QString::fromUtf8(resumeBytes);
    const qsizetype resumeFeatures = resumeLog.indexOf(QStringLiteral("\"phase\":\"features\""));
    QVERIFY2(resumeFeatures >= 0, qPrintable(resumeLog));
    const QRegularExpression zeroProgress(
        QStringLiteral("\"completed\":0.*\"event\":\"progress\".*\"total\":(\\d+)"));
    const QRegularExpressionMatch match = zeroProgress.match(resumeLog.mid(resumeFeatures));
    QVERIFY2(match.hasMatch(), qPrintable(resumeLog));
    QCOMPARE(match.captured(1).toInt(), kCopyCancelItems - written);
    QCOMPARE(resume.value(QStringLiteral("feature_groups_processed")).toInt(), kCopyCancelItems - written);
    QCOMPARE(resume.value(QStringLiteral("features_written")).toInt(), kCopyCancelItems - written);
    QCOMPARE(resume.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(resume.value(QStringLiteral("canceled")).toBool(), false);
    QCOMPARE(resume.value(QStringLiteral("featured_fresh")).toInt(), kCopyCancelItems);
    QCOMPARE(resume.value(QStringLiteral("featured_stale")).toInt(), 0);
    checkFeatureInventory(dir, kCopyCancelItems, 0);
}

void IndexerScanTest::lateNativeCompletionCancelReportsCanceled_data()
{
    QTest::addColumn<QString>("output");
    QTest::newRow("json") << QStringLiteral("--json");
    QTest::newRow("jsonl") << QStringLiteral("--progress=jsonl");
}

void IndexerScanTest::lateNativeCompletionCancelReportsCanceled()
{
    QFETCH(QString, output);
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));
    QTemporaryDir dir(cancellationFixtureTemplate());
    QVERIFY(dir.isValid());
    retainCancellationFixture(dir);
    prepareFeatureCopyFixture(dir);
    QVERIFY(!QTest::currentTestFailed());

    QByteArray bytes;
    cancelAtCheckpoint(dir, "native-complete:0", output, bytes);
    QVERIFY(!QTest::currentTestFailed());
    if (output == QLatin1String("--progress=jsonl")) {
        checkCancellationJsonl(bytes, kCopyCancelItems);
    }
    const QJsonObject result = output == QLatin1String("--json")
        ? parseJsonObject(bytes) : parseJsonlResult(bytes);
    QVERIFY2(result.value(QStringLiteral("canceled")).toBool(), bytes.constData());
    QCOMPARE(result.value(QStringLiteral("features_written")).toInt(), kCopyCancelItems);
    QCOMPARE(result.value(QStringLiteral("feature_groups_processed")).toInt(), kCopyCancelItems);
    QCOMPARE(result.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(result.value(QStringLiteral("featured_fresh")).toInt(), kCopyCancelItems);
    QCOMPARE(result.value(QStringLiteral("featured_stale")).toInt(), 0);
    QVERIFY(!result.contains(QStringLiteral("semantic")));
    checkFeatureInventory(dir, kCopyCancelItems, 0);
}

void IndexerScanTest::schemaV3StoreUpgradesInPlaceKeepingFeatureRows()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString audioDirPath = dir.filePath(QStringLiteral("audio"));
    QVERIFY(QDir().mkpath(audioDirPath));
    const QDir audioDir(audioDirPath);
    QStringList paths;
    for (int i = 0; i < 2; ++i) {
        const QString path = audioDir.filePath(QStringLiteral("up%1.wav").arg(i));
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
                QStringLiteral("sine=frequency=%1:duration=6:sample_rate=44100").arg(330 + i * 220),
                path});
        paths.push_back(path);
    }
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, paths);

    const QJsonObject first = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--json"),
    });
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), 2);
    const int featuredBefore = first.value(QStringLiteral("featured_groups")).toInt();
    QVERIFY(featuredBefore >= 1);

    // Regress the store to schema v3: version stamp back, additive table
    // gone. The upgrade must recreate the table and must NOT drop the
    // v3-shaped features rows (the historical version-mismatch drop wiped
    // them; upgrades are additive now).
    {
        QString connectionName = QStringLiteral("upgrade-mutate-%1")
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery mutate(db);
            QVERIFY(mutate.exec(QStringLiteral("UPDATE meta SET value='3' WHERE key='schema_version'")));
            QVERIFY(mutate.exec(QStringLiteral("DROP TABLE IF EXISTS file_features")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    const QJsonObject rescan = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--json"),
    });
    QCOMPARE(rescan.value(QStringLiteral("scanned")).toInt(), 0);
    QCOMPARE(rescan.value(QStringLiteral("featured_groups")).toInt(), featuredBefore);
    QCOMPARE(rescan.value(QStringLiteral("schema_version")).toInt(), 5);

    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QSqlQuery meta(db);
        QVERIFY(meta.exec(QStringLiteral("SELECT value FROM meta WHERE key='schema_version'")));
        QVERIFY(meta.next());
        QCOMPARE(meta.value(0).toString(), QStringLiteral("5"));
        QSqlQuery count(db);
        QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM features")));
        QVERIFY(count.next());
        QCOMPARE(count.value(0).toInt(), featuredBefore);
        QSqlQuery table(db);
        QVERIFY(table.exec(QStringLiteral(
            "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='file_features'")));
        QVERIFY(table.next());
        QCOMPARE(table.value(0).toInt(), 1);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
}

void IndexerScanTest::interruptedSemanticMigrationResumesWithoutDuplicateRows()
{
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {});
    runIndexer({QStringLiteral("refresh"), QStringLiteral("--library"), library,
                QStringLiteral("--features"), features, QStringLiteral("--no-semantic"),
                QStringLiteral("--json")});

    const QString connectionName = QStringLiteral("interrupted-semantic-%1")
                                       .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
        db.setDatabaseName(features);
        QVERIFY(db.open());
        QSqlQuery query(db);
        QString error;
        const QString setup = QStringLiteral(
            "UPDATE meta SET value='4' WHERE key='schema_version';"
            "CREATE TABLE embeddings_v4(content_group_id INTEGER PRIMARY KEY, model TEXT NOT NULL,"
            " version TEXT NOT NULL, dim INTEGER NOT NULL, vector BLOB NOT NULL);"
            "INSERT INTO embeddings_v4 VALUES(10, 'laion-clap-music-audioset',"
            " 'music_audioset_epoch_15_esc_90.14.pt', 512, x'00000000');"
            "CREATE TABLE track_neighbors_v4(content_group_id INTEGER NOT NULL,"
            " neighbor_group_id INTEGER NOT NULL, rank INTEGER NOT NULL, cosine REAL NOT NULL,"
            " PRIMARY KEY(content_group_id, rank));"
            "INSERT INTO track_neighbors_v4 VALUES(10, 11, 1, 0.5);"
            "INSERT INTO semantic_generations(capability, model, checkpoint_sha256, feature_revision,"
            " vector_dim, provider_path, created_at, completed_at, active) VALUES("
            " 'clap', 'laion-clap-music-audioset',"
            " 'fae3e9c087f2909c28a09dc31c8dfcdacbc42ba44c70e972b58c1bd1caf6dedd',"
            " 'clap-htsat-base-audio-window-v1', 512, 'legacy-v4-migration', 1, 1, 1);"
            "INSERT INTO embeddings VALUES(10, 1, 512, x'00000000');"
            "INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 1);");
        for (const QString &statement : setup.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            QVERIFY2(execSql(query, statement, &error), qPrintable(error));
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connectionName);

    const QJsonObject result = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--stage"), QStringLiteral("features"),
        QStringLiteral("--features"), features, QStringLiteral("--no-semantic"),
        QStringLiteral("--json"),
    });
    QCOMPARE(result.value(QStringLiteral("schema_version")).toInt(), 5);

    QString readConnection;
    QSqlDatabase db = openReadOnly(features, &readConnection);
    QVERIFY(db.open());
    QSqlQuery query(db);
    QVERIFY(query.exec(QStringLiteral(
        "SELECT COUNT(*) FROM sqlite_master WHERE type='table'"
        " AND name IN ('embeddings_v4', 'track_neighbors_v4')")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 0);
    QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM semantic_generations")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 1);
    QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM embeddings")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 1);
    QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM track_neighbors")));
    QVERIFY(query.next());
    QCOMPARE(query.value(0).toInt(), 1);
    db.close();
    QSqlDatabase::removeDatabase(readConnection);
}

void IndexerScanTest::providerStatusAllowsSlowModelInspection()
{
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {});
    runIndexer({QStringLiteral("refresh"), QStringLiteral("--library"), library,
                QStringLiteral("--features"), features, QStringLiteral("--no-semantic"),
                QStringLiteral("--json")});

    const QString provider = dir.filePath(QStringLiteral("slow-provider"));
    QFile script(provider);
    QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
    script.write(R"PY(#!/usr/bin/env python3
import json, sys, time
request = json.load(sys.stdin)
if request["operation"] == "status":
    time.sleep(5.5)
result = {
    "capability": "clap",
    "protocol_versions": [1],
    "operations": ["capabilities", "status"],
    "model": {"present": True, "valid": True},
    "model_extra_installed": True,
}
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"],
                  "event": "result", "result": result}), flush=True)
)PY");
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    QByteArray stdoutBytes;
    QByteArray stderrBytes;
    QString error;
    QElapsedTimer elapsed;
    elapsed.start();
    QVERIFY2(runProcess(muzaitenIndexPath(),
                        {QStringLiteral("doctor"), QStringLiteral("--features"), features,
                         QStringLiteral("--state"), dir.filePath(QStringLiteral("state.sqlite")),
                         QStringLiteral("--provider"), provider, QStringLiteral("--json")},
                        &stdoutBytes, &stderrBytes, &error),
             qPrintable(error.isEmpty() ? QString::fromUtf8(stderrBytes) : error));
    QVERIFY(elapsed.elapsed() >= 5'000);
    QVERIFY(elapsed.elapsed() < 20'000);
    const QJsonObject result = parseJsonObject(stdoutBytes);
    QCOMPARE(result.value(QStringLiteral("semantic")).toObject()
                 .value(QStringLiteral("state")).toString(),
             QStringLiteral("provider-ready"));
}

void IndexerScanTest::forcedRefreshCopiesWithoutTouchingAudio()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString audioDirPath = dir.filePath(QStringLiteral("audio"));
    QVERIFY(QDir().mkpath(audioDirPath));
    const QDir audioDir(audioDirPath);
    QStringList paths;
    for (int i = 0; i < 4; ++i) {
        const QString path = audioDir.filePath(QStringLiteral("copy%1.wav").arg(i));
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
                QStringLiteral("anoisesrc=color=pink:duration=%1:amplitude=0.2:sample_rate=44100:seed=%2")
                    .arg(6 + i * 3)
                    .arg(i),
                path});
        paths.push_back(path);
    }
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, paths);

    const QStringList scanArgs{
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features,
        QStringLiteral("--jobs"), QStringLiteral("2"), QStringLiteral("--json"),
    };
    const QJsonObject first = runIndexer(scanArgs);
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), 4);
    const int groups = first.value(QStringLiteral("featured_groups")).toInt();
    QVERIFY(groups >= 2);

    // Migration shape: BOTH group and per-file rows stale (an older-version
    // store meeting a newer binary). The refresh must decode representatives
    // and, as a side effect, backfill fresh file_features rows.
    {
        QString connectionName = QStringLiteral("copy-test-%1")
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery stale(db);
            QVERIFY(stale.exec(QStringLiteral("UPDATE features SET version='old'")));
            // Poison the stale cache too: a version-blind copy would leak
            // these impossible values into current group rows. The fallback
            // must decode, replace each representative's cache row, and copy
            // none of these sentinels.
            QVERIFY(stale.exec(QStringLiteral(
                "UPDATE file_features SET version='old', tempo_bpm=999, energy=999")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    const QJsonObject migration = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--stage"),
        QStringLiteral("features"), QStringLiteral("--jobs"), QStringLiteral("2"),
        QStringLiteral("--json"),
    });
    QCOMPARE(migration.value(QStringLiteral("features_written")).toInt(), groups);
    QCOMPARE(migration.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        {
            QSqlQuery freshRepresentatives(db);
            freshRepresentatives.prepare(QStringLiteral(
                "SELECT COUNT(*) FROM ("
                " SELECT content_group_id, MIN(path) AS path FROM files "
                " WHERE content_group_id IS NOT NULL AND status='ok' "
                " GROUP BY content_group_id"
                ") reps JOIN file_features ff ON ff.path=reps.path "
                "WHERE ff.version=?"));
            freshRepresentatives.addBindValue(QString::fromLatin1(Dsp::kDspVersion));
            QVERIFY(freshRepresentatives.exec());
            QVERIFY(freshRepresentatives.next());
            QCOMPARE(freshRepresentatives.value(0).toInt(), groups);

            QSqlQuery poison(db);
            QVERIFY(poison.exec(QStringLiteral(
                "SELECT COUNT(*) FROM features WHERE tempo_bpm=999 OR energy=999")));
            QVERIFY(poison.next());
            QCOMPARE(poison.value(0).toInt(), 0);
        }
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }

    // Second forced refresh with fresh per-file rows — and NO audio on disk.
    // Success is only possible on the pure copy path; any attempted decode
    // would surface as feature_groups_failed. The trigger additionally proves
    // the feature-only command does not rebuild already-clean content groups;
    // that unrelated O(files) work would erase the warm-path latency win.
    {
        QString connectionName = QStringLiteral("copy-test2-%1")
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery stale(db);
            QVERIFY(stale.exec(QStringLiteral("UPDATE features SET version='old'")));
            QVERIFY(stale.exec(QStringLiteral(
                "CREATE TRIGGER reject_unneeded_regroup BEFORE DELETE ON content_groups "
                "BEGIN SELECT RAISE(ABORT, 'feature-only refresh regrouped clean store'); END")));
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    for (const QString &path : paths) {
        QVERIFY(QFile::remove(path));
    }
    const QJsonObject copies = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--stage"),
        QStringLiteral("features"), QStringLiteral("--jobs"), QStringLiteral("2"),
        QStringLiteral("--json"),
    });
    QCOMPARE(copies.value(QStringLiteral("features_written")).toInt(), groups);
    QCOMPARE(copies.value(QStringLiteral("feature_groups_failed")).toInt(), 0);
    QCOMPARE(copies.value(QStringLiteral("featured_stale")).toInt(), 0);
    QCOMPARE(copies.value(QStringLiteral("canceled")).toBool(), false);
}

void IndexerScanTest::orphanedFileFeatureRowsAreSwept()
{
    requireTool(QStringLiteral("ffmpeg"));
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString audioDirPath = dir.filePath(QStringLiteral("audio"));
    QVERIFY(QDir().mkpath(audioDirPath));
    const QDir audioDir(audioDirPath);
    QStringList paths;
    for (int i = 0; i < 2; ++i) {
        const QString path = audioDir.filePath(QStringLiteral("sweep%1.wav").arg(i));
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
                QStringLiteral("anoisesrc=color=pink:duration=%1:amplitude=0.2:sample_rate=44100:seed=%2")
                    .arg(6 + i * 3)
                    .arg(10 + i),
                path});
        paths.push_back(path);
    }
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, paths);
    runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--json"),
    });

    // Simulate a pruned files row; the per-file scalar row must follow it on
    // the next scan that regroups (adding a third file forces that path).
    {
        QString connectionName = QStringLiteral("sweep-%1")
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(features);
            QVERIFY(db.open());
            QSqlQuery prune(db);
            prune.prepare(QStringLiteral("DELETE FROM files WHERE path = ?"));
            prune.addBindValue(paths.first());
            QVERIFY(prune.exec());
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }
    const QString extra = audioDir.filePath(QStringLiteral("sweep-extra.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100:seed=99"),
            extra});
    // The pruned file leaves the library too, or the rescan would simply
    // re-analyze it and rewrite the very row the sweep should remove.
    QVERIFY(QFile::remove(library));
    createLibrary(library, QStringList() << paths.at(1) << extra);
    runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--json"),
    });

    {
        QString connectionName;
        QSqlDatabase db = openReadOnly(features, &connectionName);
        QVERIFY(db.open());
        QSqlQuery gone(db);
        gone.prepare(QStringLiteral("SELECT COUNT(*) FROM file_features WHERE path = ?"));
        gone.addBindValue(paths.first());
        QVERIFY(gone.exec());
        QVERIFY(gone.next());
        QCOMPARE(gone.value(0).toInt(), 0);
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
    }
}

// Claim: a stream that decodes past the per-track ceiling is reported as
// oversized and leaves no duration, identity, fingerprint or scalar row,
// while the run goes on with the other files. Rejects analyzing (or partly
// recording) a stream beyond the ceiling.
void IndexerScanTest::decodeCeilingReportsOversizedWithoutPartialWrite()
{
    requireTool(QStringLiteral("ffmpeg"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));
    // 10 s decodes to about 0.9 MB of canonical PCM, 40 s to about 3.5 MB.
    const QString fits = audioDir.filePath(QStringLiteral("fits.wav"));
    const QString runaway = audioDir.filePath(QStringLiteral("runaway.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=3"), fits});
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=4"), runaway});
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {fits, runaway});

    const QJsonObject result = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--jobs"), QStringLiteral("2"),
        QStringLiteral("--decode-ceiling"), QStringLiteral("2M"), QStringLiteral("--json"),
    });
    QCOMPARE(result.value(QStringLiteral("scanned")).toInt(), 2);
    QCOMPARE(result.value(QStringLiteral("failed")).toInt(), 1);
    const QJsonObject budget = result.value(QStringLiteral("decode_budget")).toObject();
    QCOMPARE(budget.value(QStringLiteral("ceiling_bytes")).toDouble(), 2.0 * 1024 * 1024);
    QCOMPARE(budget.value(QStringLiteral("oversized")).toInt(), 1);

    const QStringList rows = storeSnapshot(features);
    QVERIFY2(rows.contains(runaway + QStringLiteral("|NULL|NULL|NULL|oversized")), qPrintable(rows.join(QLatin1Char('\n'))));
    QStringList runawayRows;
    QStringList fitsRows;
    for (const QString &row : rows) {
        if (row.startsWith(runaway + QLatin1Char('|'))) {
            runawayRows << row;
        } else if (row.startsWith(fits + QLatin1Char('|'))) {
            fitsRows << row;
        }
    }
    // The files row only, no file_features row.
    QCOMPARE(runawayRows.size(), 1);
    QCOMPARE(fitsRows.size(), 2);
    QVERIFY(fitsRows.first().endsWith(QStringLiteral("|ok")));
    QCOMPARE(result.value(QStringLiteral("featured_groups")).toInt(), 1);
}

// Claim: replacing an analyzed track at the same path with an oversized track
// clears its previous file_features row in the same committed transaction as
// the oversized files upsert, even if the run is canceled before regrouping.
void IndexerScanTest::replacingAnalyzedFileWithOversizedClearsFileFeatures()
{
    requireTool(QStringLiteral("ffmpeg"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));
    // 1. Normal refresh: replacing a fitting track at the same path with an
    //    oversized stream updates files to oversized with null identity and
    //    removes its previous file_features and group feature rows.
    const QString normalTrack = audioDir.filePath(QStringLiteral("normal-track.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=10"), normalTrack});
    const QString normalLibrary = dir.filePath(QStringLiteral("normal-library.sqlite"));
    const QString normalFeatures = dir.filePath(QStringLiteral("normal-features.sqlite"));
    const QString state = dir.filePath(QStringLiteral("state.sqlite"));
    createLibrary(normalLibrary, {normalTrack});

    const QJsonObject normalFirst = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), normalLibrary,
        QStringLiteral("--features"), normalFeatures, QStringLiteral("--state"), state,
        QStringLiteral("--jobs"), QStringLiteral("1"),
        QStringLiteral("--decode-ceiling"), QStringLiteral("2M"), QStringLiteral("--json"),
    });
    QCOMPARE(normalFirst.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(normalFirst.value(QStringLiteral("failed")).toInt(), 0);
    QCOMPARE(normalFirst.value(QStringLiteral("featured_groups")).toInt(), 1);
    QCOMPARE(storeSnapshot(normalFeatures).size(), 2);

    const QFileInfo normalPrevious(normalTrack);
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=13"), normalTrack});
    {
        QFile file(normalTrack);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.setFileTime(normalPrevious.lastModified().addSecs(10), QFileDevice::FileModificationTime));
    }
    QVERIFY(QFile::remove(normalLibrary));
    createLibrary(normalLibrary, {normalTrack});
    const QJsonObject normalSecond = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), normalLibrary,
        QStringLiteral("--features"), normalFeatures, QStringLiteral("--state"), state,
        QStringLiteral("--jobs"), QStringLiteral("1"),
        QStringLiteral("--decode-ceiling"), QStringLiteral("2M"), QStringLiteral("--json"),
    });
    QCOMPARE(normalSecond.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(normalSecond.value(QStringLiteral("failed")).toInt(), 1);
    QCOMPARE(normalSecond.value(QStringLiteral("decode_budget")).toObject().value(QStringLiteral("oversized")).toInt(), 1);
    QCOMPARE(normalSecond.value(QStringLiteral("featured_groups")).toInt(), 0);
    QCOMPARE(storeSnapshot(normalFeatures), QStringList{normalTrack + QStringLiteral("|NULL|NULL|NULL|oversized")});

    // 2. Canceled before regrouping: proves file_features is deleted inside the
    //    same committed transaction as the oversized files upsert, rather than
    //    relying on deleteOrphanedGroupRows() later.
    const QString track = audioDir.filePath(QStringLiteral("a-track.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=10:amplitude=0.2:sample_rate=44100:seed=11"), track});
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {track});

    const QJsonObject first = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--state"), state,
        QStringLiteral("--jobs"), QStringLiteral("1"),
        QStringLiteral("--decode-ceiling"), QStringLiteral("2M"), QStringLiteral("--json"),
    });
    QCOMPARE(first.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(first.value(QStringLiteral("failed")).toInt(), 0);
    QCOMPARE(first.value(QStringLiteral("featured_groups")).toInt(), 1);
    QCOMPARE(storeSnapshot(features).size(), 2);

    const QFileInfo previousInfo(track);
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=40:amplitude=0.2:sample_rate=44100:seed=12"), track});
    {
        QFile file(track);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.setFileTime(previousInfo.lastModified().addSecs(10), QFileDevice::FileModificationTime));
    }
    const QString stalled = audioDir.filePath(QStringLiteral("z-stalled.wav"));
    QCOMPARE(::mkfifo(QFile::encodeName(stalled).constData(), 0600), 0);
    QVERIFY(QFile::remove(library));
    createLibrary(library, {track, stalled});

    {
        QProcess process;
        const auto releaseStalled = qScopeGuard([&stalled]() {
            const int fd = ::open(QFile::encodeName(stalled).constData(), O_WRONLY | O_NONBLOCK);
            if (fd >= 0) ::close(fd);
        });
        process.setReadChannel(QProcess::StandardError);
        process.start(muzaitenIndexPath(), {
            QStringLiteral("features"),
            QStringLiteral("refresh"), QStringLiteral("--library"), library,
            QStringLiteral("--features"), features, QStringLiteral("--state"), state,
            QStringLiteral("--no-semantic"), QStringLiteral("--jobs"), QStringLiteral("1"),
            QStringLiteral("--decode-ceiling"), QStringLiteral("2M"),
            QStringLiteral("--progress=jsonl"), QStringLiteral("--verbose"),
        });
        QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));
        QByteArray verboseBytes;
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 30000 && process.state() != QProcess::NotRunning
               && !verboseBytes.contains(QFile::encodeName(track) + '\n')) {
            process.waitForReadyRead(200);
            verboseBytes.append(process.readAllStandardError());
        }
        QVERIFY2(verboseBytes.contains(QFile::encodeName(track) + '\n'), qPrintable(QString::fromUtf8(verboseBytes)));
        process.terminate();
        QVERIFY2(process.waitForFinished(30000), qPrintable(process.errorString()));
        QCOMPARE(process.exitCode(), 130);
    }

    const QStringList canceledRows = storeSnapshot(features);
    QCOMPARE(canceledRows, QStringList{track + QStringLiteral("|NULL|NULL|NULL|oversized")});
}

void IndexerScanTest::semanticProviderCancelEmitsTerminalResult_data()
{
    QTest::addColumn<QString>("stage");
    QTest::addColumn<QString>("output");
    QTest::newRow("scan-jsonl") << QStringLiteral("scan") << QStringLiteral("--progress=jsonl");
    QTest::newRow("scan-json") << QStringLiteral("scan") << QStringLiteral("--json");
    QTest::newRow("neighbors-jsonl") << QStringLiteral("neighbors") << QStringLiteral("--progress=jsonl");
}

void IndexerScanTest::semanticProviderCancelEmitsTerminalResult()
{
    QFETCH(QString, stage);
    QFETCH(QString, output);
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    const QString state = dir.filePath(QStringLiteral("state.sqlite"));
    const QString readyMarker = dir.filePath(QStringLiteral("provider-ready"));
    createLibrary(library, {});

    const QString provider = dir.filePath(QStringLiteral("slow-cancel-provider"));
    QFile script(provider);
    QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
    script.write(R"PY(#!/usr/bin/env python3
import json, os, pathlib, signal, sys, time

stop = False
def on_term(_sig, _frame):
    global stop
    stop = True
signal.signal(signal.SIGTERM, on_term)
signal.signal(signal.SIGINT, on_term)

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]
wait_op = os.environ["MUZAITEN_TEST_WAIT_OP"]
marker = pathlib.Path(os.environ["MUZAITEN_TEST_READY_MARKER"])

if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)

if op == wait_op:
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "phase",
                      "phase": f"semantic-{op}"}), flush=True)
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "progress",
                      "phase": f"semantic-{op}", "completed": 0, "total": 1}), flush=True)
    marker.write_text(op)
    deadline = time.monotonic() + 30
    while not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    sys.exit(130)

if op == "scan":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"embedded": 1}}), flush=True)
    sys.exit(0)

sys.exit(2)
)PY");
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MUZAITEN_TEST_WAIT_OP"), stage);
    env.insert(QStringLiteral("MUZAITEN_TEST_READY_MARKER"), readyMarker);
    process.setProcessEnvironment(env);
    process.start(muzaitenIndexPath(), {
            QStringLiteral("features"),
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--state"), state,
        QStringLiteral("--semantic"), QStringLiteral("--provider"), provider,
        QStringLiteral("--jobs"), QStringLiteral("1"), output,
    });
    QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));

    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(readyMarker), 15000);
    process.terminate();
    QVERIFY2(process.waitForFinished(15000), qPrintable(process.errorString()));
    const QByteArray stdoutBytes = process.readAllStandardOutput();
    const QByteArray stderrBytes = process.readAllStandardError();
    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 130);

    QJsonObject result;
    if (output == QLatin1String("--progress=jsonl")) {
        const QList<QByteArray> lines = stdoutBytes.trimmed().split('\n');
        QVERIFY2(!lines.isEmpty(), qPrintable(QString::fromUtf8(stderrBytes)));
        const QJsonObject terminal = parseJsonObject(lines.last());
        QCOMPARE(terminal.value(QStringLiteral("protocol_version")).toInt(), 1);
        QCOMPARE(terminal.value(QStringLiteral("event")).toString(), QStringLiteral("result"));
        result = terminal.value(QStringLiteral("result")).toObject();
    } else {
        result = parseJsonObject(stdoutBytes);
    }
    QVERIFY2(result.value(QStringLiteral("canceled")).toBool(), stdoutBytes.constData());
    const QJsonObject semantic = result.value(QStringLiteral("semantic")).toObject();
    QCOMPARE(semantic.value(QStringLiteral("state")).toString(), QStringLiteral("canceled"));
    if (stage == QLatin1String("neighbors")) {
        QCOMPARE(semantic.value(QStringLiteral("scan")).toObject().value(QStringLiteral("embedded")).toInt(), 1);
    }
}

void IndexerScanTest::semanticProviderCancelWithPinnedWalReaderFinishesUnderDeadline()
{
    QVERIFY(QFileInfo::exists(muzaitenIndexPath()));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    const QString state = dir.filePath(QStringLiteral("state.sqlite"));
    const QString pinnedMarker = dir.filePath(QStringLiteral("reader-pinned"));
    const QString committedMarker = dir.filePath(QStringLiteral("provider-committed"));
    createLibrary(library, {});

    // Seed the features DB once so a reader can open a WAL snapshot before the
    // semantic provider writes to it.
    runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--state"), state,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--json"),
    });

    const QString provider = dir.filePath(QStringLiteral("wal-writer-provider"));
    QFile script(provider);
    QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
    script.write(R"PY(#!/usr/bin/env python3
import json, os, pathlib, signal, sqlite3, sys, time

stop = False
def on_term(_sig, _frame):
    global stop
    stop = True
signal.signal(signal.SIGTERM, on_term)
signal.signal(signal.SIGINT, on_term)

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]

if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)

if op == "scan":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "phase",
                      "phase": "semantic-scan"}), flush=True)
    pinned = pathlib.Path(os.environ["MUZAITEN_TEST_PINNED_MARKER"])
    committed = pathlib.Path(os.environ["MUZAITEN_TEST_COMMITTED_MARKER"])
    deadline = time.monotonic() + 15
    while not pinned.exists() and not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    conn = sqlite3.connect(request["parameters"]["features"])
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("INSERT OR REPLACE INTO meta(key, value) VALUES('test.wal.marker', 'pinned-write')")
    conn.commit()
    conn.close()
    committed.write_text("committed")
    deadline = time.monotonic() + 30
    while not stop and time.monotonic() < deadline:
        time.sleep(0.02)
    sys.exit(130)

sys.exit(2)
)PY");
    script.close();
    QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    // Hold an open read transaction on features.sqlite so any blocking TRUNCATE
    // checkpoint would stall for the full SQLite busy timeout (5000 ms).
    QString readerConnName;
    QSqlDatabase readerDb = openReadOnly(features, &readerConnName);
    QVERIFY(readerDb.open());
    const auto closeReader = qScopeGuard([&] {
        if (readerDb.isOpen()) {
            QSqlQuery endTx(readerDb);
            endTx.exec(QStringLiteral("ROLLBACK"));
            readerDb.close();
        }
        readerDb = QSqlDatabase();
        QSqlDatabase::removeDatabase(readerConnName);
    });
    {
        QSqlQuery pin(readerDb);
        QVERIFY2(pin.exec(QStringLiteral("BEGIN")), qPrintable(pin.lastError().text()));
        QVERIFY2(pin.exec(QStringLiteral("SELECT COUNT(*) FROM meta")), qPrintable(pin.lastError().text()));
        QVERIFY(pin.next());
    }

    QProcess process;
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MUZAITEN_TEST_PINNED_MARKER"), pinnedMarker);
    env.insert(QStringLiteral("MUZAITEN_TEST_COMMITTED_MARKER"), committedMarker);
    process.setProcessEnvironment(env);
    process.start(muzaitenIndexPath(), {
            QStringLiteral("features"),
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--state"), state,
        QStringLiteral("--semantic"), QStringLiteral("--provider"), provider,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--progress=jsonl"),
    });
    QVERIFY2(process.waitForStarted(5000), qPrintable(process.errorString()));

    {
        QFile marker(pinnedMarker);
        QVERIFY(marker.open(QIODevice::WriteOnly | QIODevice::Truncate));
        marker.write("pinned");
    }
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(committedMarker), 15000);
    const QFileInfo walInfo(features + QStringLiteral("-wal"));
    QVERIFY2(walInfo.exists() && walInfo.size() > 0, "Expected non-empty WAL behind pinned reader");

    // AnalysisService::cancel enforces a 3000 ms kill deadline for semantic phases.
    QElapsedTimer cancelTimer;
    cancelTimer.start();
    process.terminate();
    QVERIFY2(process.waitForFinished(2500),
             qPrintable(QStringLiteral("Canceled indexer stalled behind pinned WAL reader (%1 ms)")
                            .arg(cancelTimer.elapsed())));
    QCOMPARE(process.exitStatus(), QProcess::NormalExit);
    QCOMPARE(process.exitCode(), 130);

    const QByteArray stdoutBytes = process.readAllStandardOutput();
    const QList<QByteArray> lines = stdoutBytes.trimmed().split('\n');
    QVERIFY(!lines.isEmpty());
    const QJsonObject terminal = parseJsonObject(lines.last());
    QCOMPARE(terminal.value(QStringLiteral("protocol_version")).toInt(), 1);
    QCOMPARE(terminal.value(QStringLiteral("event")).toString(), QStringLiteral("result"));
    const QJsonObject result = terminal.value(QStringLiteral("result")).toObject();
    QVERIFY2(result.value(QStringLiteral("canceled")).toBool(), stdoutBytes.constData());
    QCOMPARE(result.value(QStringLiteral("semantic")).toObject().value(QStringLiteral("state")).toString(),
             QStringLiteral("canceled"));

    // Also verify the normal post-provider completion checkpoint does not stall
    // behind a pinned WAL reader (so final exit and late cancellation both stay
    // well under the desktop cancel deadline).
    const QString fastProvider = dir.filePath(QStringLiteral("wal-fast-complete-provider"));
    QFile fastScript(fastProvider);
    QVERIFY(fastScript.open(QIODevice::WriteOnly | QIODevice::Truncate));
    fastScript.write(R"PY(#!/usr/bin/env python3
import json, sqlite3, sys

request = json.load(sys.stdin)
op = request["operation"]
rid = request["request_id"]
if op == "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"capability": "clap", "protocol_versions": [1],
                                 "operations": ["capabilities", "scan", "neighbors"]}}), flush=True)
    sys.exit(0)
if op == "scan":
    conn = sqlite3.connect(request["parameters"]["features"])
    conn.execute("PRAGMA journal_mode=WAL")
    conn.execute("INSERT OR REPLACE INTO meta(key, value) VALUES('test.wal.marker', 'pinned-complete')")
    conn.commit()
    conn.close()
    print(json.dumps({"protocol_version": 1, "request_id": rid, "event": "result",
                      "result": {"embedded": 0}}), flush=True)
    sys.exit(0)
sys.exit(2)
)PY");
    fastScript.close();
    QVERIFY(fastScript.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    QProcess completeProcess;
    QElapsedTimer completeTimer;
    completeTimer.start();
    completeProcess.start(muzaitenIndexPath(), {
            QStringLiteral("features"),
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--state"), state,
        QStringLiteral("--semantic"), QStringLiteral("--provider"), fastProvider,
        QStringLiteral("--jobs"), QStringLiteral("1"), QStringLiteral("--progress=jsonl"),
    });
    QVERIFY2(completeProcess.waitForStarted(5000), qPrintable(completeProcess.errorString()));
    QVERIFY2(completeProcess.waitForFinished(2500),
             qPrintable(QStringLiteral("Post-semantic completion checkpoint stalled behind pinned WAL reader (%1 ms)")
                            .arg(completeTimer.elapsed())));
    QCOMPARE(completeProcess.exitStatus(), QProcess::NormalExit);
    QCOMPARE(completeProcess.exitCode(), 0);
    const QList<QByteArray> completeLines = completeProcess.readAllStandardOutput().trimmed().split('\n');
    QVERIFY(!completeLines.isEmpty());
    const QJsonObject completeTerminal = parseJsonObject(completeLines.last());
    QCOMPARE(completeTerminal.value(QStringLiteral("event")).toString(), QStringLiteral("result"));
    QCOMPARE(completeTerminal.value(QStringLiteral("result")).toObject()
                 .value(QStringLiteral("semantic")).toObject()
                 .value(QStringLiteral("state")).toString(),
             QStringLiteral("ready"));
}

// Claim: the decoded-memory budget bounds what admitted tracks reserve
// together, to the budget, or to one track's reservation when a track alone
// exceeds it, and a failed decode returns its reservation; identity and
// features are byte-identical to an unbudgeted run. Rejects running past the
// budget and admission that changes results.
void IndexerScanTest::decodeBudgetBoundsReservationsWithoutChangingResults()
{
    requireTool(QStringLiteral("ffmpeg"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));
    QStringList files;
    for (int index = 0; index < 4; ++index) {
        const QString file = audioDir.filePath(QStringLiteral("budget-%1.wav").arg(index));
        ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
                QStringLiteral("anoisesrc=color=pink:duration=12:amplitude=0.2:sample_rate=44100:seed=%1")
                    .arg(20 + index),
                file});
        files << file;
    }
    // A failed decode in the middle: under an exclusive budget a reservation
    // it kept would stall every later track.
    const QString broken = audioDir.filePath(QStringLiteral("budget-1-broken.wav"));
    {
        QFile file(broken);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(QByteArray(4096, 'x'));
    }
    files << broken;
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    createLibrary(library, files);

    const auto run = [&](const QString &name, const QString &jobs, const QString &budget) {
        return runIndexer({
            QStringLiteral("refresh"), QStringLiteral("--library"), library,
            QStringLiteral("--features"), dir.filePath(name + QStringLiteral(".sqlite")),
            QStringLiteral("--jobs"), jobs, QStringLiteral("--decode-budget"), budget, QStringLiteral("--json"),
        });
    };
    const auto peak = [](const QJsonObject &result) {
        return static_cast<qint64>(
            result.value(QStringLiteral("decode_budget")).toObject().value(QStringLiteral("peak_reserved_bytes")).toDouble());
    };
    const auto exclusive = [](const QJsonObject &result) {
        return result.value(QStringLiteral("decode_budget")).toObject().value(QStringLiteral("exclusive_admissions")).toInt();
    };

    // One worker, no budget: the peak is the largest single reservation.
    const QJsonObject serial = run(QStringLiteral("serial"), QStringLiteral("1"), QStringLiteral("0"));
    const qint64 oneTrack = peak(serial);
    QVERIFY(oneTrack > 0);
    const QJsonObject unbudgeted = run(QStringLiteral("unbudgeted"), QStringLiteral("4"), QStringLiteral("0"));
    QCOMPARE(unbudgeted.value(QStringLiteral("failed")).toInt(), 1);

    // Room for one and a half tracks: two never run together.
    const qint64 budget = oneTrack * 3 / 2;
    const QJsonObject bounded = run(QStringLiteral("bounded"), QStringLiteral("4"), QString::number(budget));
    QVERIFY2(peak(bounded) <= budget, qPrintable(QStringLiteral("peak %1 > budget %2").arg(peak(bounded)).arg(budget)));
    QCOMPARE(exclusive(bounded), 0);

    // Every track larger than the budget: each runs alone.
    const QJsonObject exclusiveRun = run(QStringLiteral("exclusive"), QStringLiteral("4"), QStringLiteral("1"));
    QVERIFY2(peak(exclusiveRun) <= oneTrack,
             qPrintable(QStringLiteral("peak %1 > one track %2").arg(peak(exclusiveRun)).arg(oneTrack)));
    QCOMPARE(exclusive(exclusiveRun), files.size());
    QCOMPARE(exclusiveRun.value(QStringLiteral("scanned")).toInt(), files.size());
    QCOMPARE(exclusiveRun.value(QStringLiteral("failed")).toInt(), 1);

    const QStringList expected = storeSnapshot(dir.filePath(QStringLiteral("unbudgeted.sqlite")));
    QCOMPARE(expected.size(), 2 * 4 + 1);
    QCOMPARE(storeSnapshot(dir.filePath(QStringLiteral("serial.sqlite"))), expected);
    QCOMPARE(storeSnapshot(dir.filePath(QStringLiteral("bounded.sqlite"))), expected);
    QCOMPARE(storeSnapshot(dir.filePath(QStringLiteral("exclusive.sqlite"))), expected);
}

void IndexerScanTest::refreshCheckpointsWalToZero()
{
    requireTool(QStringLiteral("ffmpeg"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QDir audioDir(dir.filePath(QStringLiteral("audio")));
    QVERIFY(QDir().mkpath(audioDir.absolutePath()));
    const QString clip = audioDir.filePath(QStringLiteral("wal-check.wav"));
    ffmpeg({QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
            QStringLiteral("anoisesrc=color=pink:duration=3:amplitude=0.2:sample_rate=44100:seed=9"), clip});
    const QString library = dir.filePath(QStringLiteral("library.sqlite"));
    const QString features = dir.filePath(QStringLiteral("features.sqlite"));
    createLibrary(library, {clip});

    const QJsonObject result = runIndexer({
        QStringLiteral("refresh"), QStringLiteral("--library"), library,
        QStringLiteral("--features"), features, QStringLiteral("--jobs"), QStringLiteral("1"),
        QStringLiteral("--json"),
    });
    QCOMPARE(result.value(QStringLiteral("scanned")).toInt(), 1);
    QCOMPARE(result.value(QStringLiteral("failed")).toInt(), 0);
    QVERIFY(QFileInfo::exists(features));

    const QFileInfo walInfo(features + QStringLiteral("-wal"));
    QVERIFY2(!walInfo.exists() || walInfo.size() == 0,
             qPrintable(QStringLiteral("Expected checkpointed WAL, got %1 bytes").arg(walInfo.size())));
}

QTEST_MAIN(IndexerScanTest)
#include "test_features_refresh.moc"
