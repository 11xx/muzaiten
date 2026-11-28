#include "projections/MappedProjection.h"

#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

using namespace muzaiten::projections;

namespace {
constexpr std::array<char, 8> kTestMagic = {'M', 'Z', 'T', 'T', 'S', 'T', '1', '\0'};
constexpr std::uint32_t kTestVersion = 1;
} // namespace

class MappedProjectionTest final : public QObject {
    Q_OBJECT

private slots:
    void roundTripSectionsAndVerifyChecksum()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("sample.idx"));

        const std::vector<std::uint64_t> ids = {10, 20, 30, 40, 50};
        const std::vector<float> vals = {1.5F, -2.25F, 3.75F, 0.0F};
        const std::string text = "hello-mapped-projection";

        const std::array<SectionSpec, 3> sections{{
            {1, 8, std::as_bytes(std::span(ids))},
            {2, 16, std::as_bytes(std::span(vals))},
            {3, 1, std::span(reinterpret_cast<const std::byte *>(text.data()), text.size())},
        }};

        QString err;
        QVERIFY2(writeMappedProjection(path, kTestMagic, kTestVersion, "stamp-v1", sections, &err),
                 qPrintable(err));

        OpenOptions opts;
        opts.expectedStamp = "stamp-v1";
        opts.verifyPayloadChecksum = true;
        opts.ignoreEnvDisable = true;
        const auto res = openMappedProjection(path, kTestMagic, kTestVersion, opts);
        QVERIFY2(static_cast<bool>(res), qPrintable(res.error));
        QCOMPARE(res.failure, OpenFailure::None);
        QCOMPARE(res.snapshot->stamp(), std::string_view("stamp-v1"));
        QVERIFY(res.snapshot->verifyPayloadChecksum());

        const auto gotIds = res.snapshot->sectionAs<std::uint64_t>(1);
        QVERIFY(gotIds.has_value());
        QCOMPARE(gotIds->size(), ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) QCOMPARE((*gotIds)[i], ids[i]);

        const auto gotVals = res.snapshot->sectionAs<float>(2);
        QVERIFY(gotVals.has_value());
        QCOMPARE(gotVals->size(), vals.size());
        QCOMPARE((*gotVals)[0], 1.5F);
        QCOMPARE((*gotVals)[2], 3.75F);

        const auto gotText = res.snapshot->sectionAs<char>(3);
        QVERIFY(gotText.has_value());
        QCOMPARE(std::string_view(gotText->data(), gotText->size()), std::string_view(text));
        QVERIFY(!res.snapshot->section(999).has_value());
    }

    void rejectsCorruptStaleWrongVersionAndNonLocalFs()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("check.idx"));

        const std::vector<std::uint32_t> data = {1, 2, 3, 4, 5, 6, 7, 8};
        const std::array<SectionSpec, 1> sections{{{1, 8, std::as_bytes(std::span(data))}}};
        QVERIFY(writeMappedProjection(path, kTestMagic, kTestVersion, "stamp-A", sections));

        // Stale stamp rejected
        {
            OpenOptions opts;
            opts.expectedStamp = "stamp-B";
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(path, kTestMagic, kTestVersion, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::StampMismatch);
        }

        // Wrong version rejected
        {
            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(path, kTestMagic, kTestVersion + 1, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::BadVersion);
        }

        // Wrong magic rejected
        {
            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            constexpr std::array<char, 8> otherMagic = {'O', 'T', 'H', 'E', 'R', '!', '!', '\0'};
            const auto res = openMappedProjection(path, otherMagic, kTestVersion, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::BadMagic);
        }

        // Non-local filesystem hook falls back cleanly
        {
            OpenOptions opts;
            opts.forceRejectFilesystem = true;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(path, kTestMagic, kTestVersion, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::NonLocalFilesystem);
        }

        // Payload bitflip detected by verifyPayloadChecksum
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::ReadWrite));
            const qint64 pos = f.size() - 12;
            QVERIFY(f.seek(pos));
            char b = 0;
            QCOMPARE(f.read(&b, 1), qint64{1});
            b ^= 0x5A;
            QVERIFY(f.seek(pos));
            QCOMPARE(f.write(&b, 1), qint64{1});
            f.close();

            OpenOptions opts;
            opts.verifyPayloadChecksum = true;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(path, kTestMagic, kTestVersion, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::CorruptHeader);
        }

        // Header corruption detected even without verifyPayloadChecksum
        {
            QVERIFY(writeMappedProjection(path, kTestMagic, kTestVersion, "stamp-A", sections));
            QFile f(path);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.seek(64)); // stamp byte covered by headerChecksum
            const char x = 'Z';
            QCOMPARE(f.write(&x, 1), qint64{1});
            f.close();

            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(path, kTestMagic, kTestVersion, opts);
            QVERIFY(!res);
            QCOMPARE(res.failure, OpenFailure::CorruptHeader);
        }
    }

    void concurrentAtomicSwapKeepsOldSnapshotValid()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("swap.idx"));

        std::vector<std::uint64_t> initial(4096, 0xCAFEBABE12345678ULL);
        const std::array<SectionSpec, 1> initSec{{{1, 8, std::as_bytes(std::span(initial))}}};
        QVERIFY(writeMappedProjection(path, kTestMagic, kTestVersion, "gen-0", initSec));

        OpenOptions opts;
        opts.ignoreEnvDisable = true;
        const auto pinned = openMappedProjection(path, kTestMagic, kTestVersion, opts);
        QVERIFY(static_cast<bool>(pinned));

        // Atomically replace the target file 25 times from a writer thread while reading pinned snapshot
        std::atomic<bool> writerOk{true};
        std::thread writer([&] {
            for (int gen = 1; gen <= 25; ++gen) {
                std::vector<std::uint64_t> payload(2048 + gen * 37, static_cast<std::uint64_t>(gen));
                const std::array<SectionSpec, 1> sec{{{1, 8, std::as_bytes(std::span(payload))}}};
                const std::string stamp = "gen-" + std::to_string(gen);
                if (!writeMappedProjection(path, kTestMagic, kTestVersion, stamp, sec)) {
                    writerOk.store(false);
                    break;
                }
            }
        });

        for (int iter = 0; iter < 50; ++iter) {
            const auto s = pinned.snapshot->sectionAs<std::uint64_t>(1);
            QVERIFY(s.has_value());
            QCOMPARE(s->size(), initial.size());
            QCOMPARE((*s)[0], 0xCAFEBABE12345678ULL);
            QCOMPARE((*s)[4095], 0xCAFEBABE12345678ULL);
            QVERIFY(pinned.snapshot->verifyPayloadChecksum());
        }
        writer.join();
        QVERIFY(writerOk.load());

        const auto latest = openMappedProjection(path, kTestMagic, kTestVersion, opts);
        QVERIFY(static_cast<bool>(latest));
        QCOMPARE(latest.snapshot->stamp(), std::string_view("gen-25"));
        const auto latestSec = latest.snapshot->sectionAs<std::uint64_t>(1);
        QVERIFY(latestSec.has_value());
        QCOMPARE((*latestSec)[0], std::uint64_t{25});
    }

    void sqliteStampDetectsWalWritesAndCheckpoints()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(QStringLiteral("test.sqlite"));
        const QString connName = QStringLiteral("stamp-test-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connName);
            db.setDatabaseName(dbPath);
            QVERIFY(db.open());
            QSqlQuery q(db);
            QVERIFY(q.exec(QStringLiteral("PRAGMA journal_mode=WAL")));
            QVERIFY(q.exec(QStringLiteral("CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO t VALUES(1, 'alpha')")));

            const std::string s1 = sqliteFileStamp(dbPath);
            QVERIFY(!s1.empty());

            // In-place update inside WAL changes stamp immediately
            QVERIFY(q.exec(QStringLiteral("UPDATE t SET v = 'bravo' WHERE id = 1")));
            const std::string s2 = sqliteFileStamp(dbPath);
            QVERIFY(!s2.empty());
            QVERIFY(s1 != s2);

            // Checkpoint TRUNCATE changes stamp again
            QVERIFY(q.exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)")));
            const std::string s3 = sqliteFileStamp(dbPath);
            QVERIFY(!s3.empty());
            QVERIFY(s2 != s3);
            db.close();
        }
        QSqlDatabase::removeDatabase(connName);
    }
};

QTEST_MAIN(MappedProjectionTest)
#include "test_mapped_projection.moc"
