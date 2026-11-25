#include "StoreFixtureFile.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QEventLoop>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUuid>
#include <memory>
#include <stdexcept>

namespace {
class WriterFixture final {
public:
    WriterFixture() : writer(StoreFixtureFile::at(directory.filePath(QStringLiteral("history.sqlite")))) {}
    WriterFixture(const QString &historyPath, const QString &deliveryPath)
        : writer(StoreFixtureFile::at(historyPath), StoreFixtureFile::at(deliveryPath)) {}
    ~WriterFixture()
    {
        QEventLoop loop;
        bool stopped = false;
        QObject::connect(&writer, &HistoryWriter::stopped, &loop, [&] { stopped = true; loop.quit(); });
        QTimer::singleShot(5000, &loop, &QEventLoop::quit);
        writer.stop();
        if (!stopped) loop.exec();
        if (!stopped)
            QTest::qFail("History writer did not stop", __FILE__, __LINE__);
    }
    QTemporaryDir directory;
    HistoryWriter writer;
};
struct Completion {
    bool done = false;
    bool ok = false;
};

int deliveryRowsFor(const QString &path, const QString &destination)
{
    const QString conn = QStringLiteral("hw-delivery-check-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    int rows = -1;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
        if (db.open()) {
            QSqlQuery query(db);
            if (query.prepare(QStringLiteral("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?"))) {
                query.addBindValue(destination);
                if (query.exec() && query.next()) rows = query.value(0).toInt();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
    return rows;
}
}

class HistoryWriterTest final : public QObject {
    Q_OBJECT
private slots:
    // Invalid input reports failure to its caller without turning a healthy
    // persistence barrier into an unclean shutdown.
    void rejectedInputLeavesFlushClean()
    {
        WriterFixture fixture;
        QVERIFY(fixture.directory.isValid());
        QSignalSpy failed(&fixture.writer, &HistoryWriter::writeFailed);
        const auto rejection = std::make_shared<Completion>();
        fixture.writer.recordListen({}, 0, {}, [rejection](Async::Result<qint64> result) {
            rejection->ok = result.status == Async::Status::Failed;
            rejection->done = true;
        });
        QTRY_VERIFY(rejection->done);
        QVERIFY(rejection->ok);
        QCOMPARE(failed.count(), 1);

        const auto flush = std::make_shared<Completion>();
        fixture.writer.flush(this, [flush](bool ok) { flush->ok = ok; flush->done = true; });
        QTRY_VERIFY(flush->done);
        QVERIFY2(flush->ok, "Rejected history input must not poison the persistence barrier");
    }

    // A rejected input cannot hide a preceding storage failure. Only a later
    // successful transaction establishes that the writer has recovered.
    void rejectedInputPreservesAnEarlierFailure()
    {
        WriterFixture fixture;
        QVERIFY(fixture.directory.isValid());
        QSignalSpy failed(&fixture.writer, &HistoryWriter::writeFailed);
        fixture.writer.write([](ListenHistoryStore &) -> qint64 {
            throw std::runtime_error("Injected history write failure");
        });
        fixture.writer.recordListen({}, 0, {});
        QTRY_COMPARE(failed.count(), 2);

        const auto flush = std::make_shared<Completion>();
        fixture.writer.flush(this, [flush](bool ok) { flush->ok = ok; flush->done = true; });
        QTRY_VERIFY(flush->done);
        QVERIFY2(!flush->ok, "Rejecting input must not clear a genuine storage failure");

        Track track;
        track.path = QStringLiteral("/music/recovered.flac");
        track.title = QStringLiteral("Recovered");
        const auto commit = std::make_shared<Completion>();
        fixture.writer.recordListen(track, 1000, {}, [commit](Async::Result<qint64> result) {
            commit->ok = result.ok();
            commit->done = true;
        });
        QTRY_VERIFY(commit->done);
        QVERIFY(commit->ok);
        const auto recovery = std::make_shared<Completion>();
        fixture.writer.flush(this, [recovery](bool ok) { recovery->ok = ok; recovery->done = true; });
        QTRY_VERIFY(recovery->done);
        QVERIFY(recovery->ok);
    }

    void bridgedWriterForgetsDestinationAtomicallyAndKeepsRecording()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        const QString deliveryPath = dir.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const QString target = QStringLiteral("4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c");
        const QString other = QStringLiteral("5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f");

        Track track;
        track.path = QStringLiteral("/music/bridged.flac");
        track.title = QStringLiteral("Bridged");
        track.artistName = QStringLiteral("Artist");
        track.durationMs = 180000;

        {
            ListenHistoryStore seed(historyPath);
            QVERIFY(seed.isOpen());
            const qint64 listen = seed.recordListen(track, 1000, {target, other});
            QVERIFY(listen > 0);
            ScrobbleDeliveryStore legacy({StoreFixtureFile::at(deliveryPath), ScrobbleDeliveryStore::legacyGeneration});
            QVERIFY(legacy.isOpen());
            QVERIFY(legacy.seedLegacy(listen, 1000, track, target, false));
            QVERIFY(legacy.seedLegacy(listen, 1000, track, other, false));
            ScrobbleDeliveryStore adopted({StoreFixtureFile::at(deliveryPath), QStringLiteral("adopted-gen-1")});
            QVERIFY(adopted.isOpen());
            QCOMPARE(adopted.owe({QStringLiteral("listen_0123456789abcdef0123456789"), 2000, track},
                                 {target, other}, true), 2);
        }

        WriterFixture fixture(historyPath, deliveryPath);

        Track fresh = track;
        fresh.title = QStringLiteral("Fresh");
        const auto recorded = std::make_shared<Completion>();
        fixture.writer.recordListen(fresh, 3000, {target, other}, [recorded](Async::Result<qint64> result) {
            recorded->ok = result.ok() && *result.value > 0;
            recorded->done = true;
        });
        QTRY_VERIFY(recorded->done);
        QVERIFY(recorded->ok);

        const auto forgotten = std::make_shared<Completion>();
        fixture.writer.write([target](ListenHistoryStore &store) { return store.forgetDestination(target); },
            [forgotten](Async::Result<qint64> result) {
                forgotten->ok = result.ok() && *result.value > 0;
                forgotten->done = true;
            });
        QTRY_VERIFY(forgotten->done);
        QVERIFY(forgotten->ok);

        QCOMPARE(deliveryRowsFor(deliveryPath, target), 0);
        QCOMPARE(deliveryRowsFor(deliveryPath, other), 2);
        {
            ListenHistoryStore inspect(historyPath);
            QVERIFY(inspect.isOpen());
            QVERIFY(inspect.bindBridgedDeliveries(deliveryPath));
            QCOMPARE(inspect.pendingCount(target), 0);
            QCOMPARE(inspect.sentCount(target), 0);
            QCOMPARE(inspect.pendingCount(other), 2);
            QCOMPARE(inspect.totalCount(), 2);
        }

        // Inject a delete failure on listen_deliveries and verify both stores roll back.
        const QString conn = QStringLiteral("hw-trigger-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), conn);
            db.setDatabaseName(historyPath);
            QVERIFY(db.open());
            QSqlQuery trigger(db);
            QVERIFY(trigger.exec(QStringLiteral(
                "CREATE TRIGGER reject_hw_forget BEFORE DELETE ON listen_deliveries "
                "BEGIN SELECT RAISE(ABORT, 'blocked'); END")));
            db.close();
        }
        QSqlDatabase::removeDatabase(conn);

        const auto failed = std::make_shared<Completion>();
        fixture.writer.write([other](ListenHistoryStore &store) { return store.forgetDestination(other); },
            [failed](Async::Result<qint64> result) {
                failed->ok = result.status == Async::Status::Failed;
                failed->done = true;
            });
        QTRY_VERIFY(failed->done);
        QVERIFY(failed->ok);
        QCOMPARE(deliveryRowsFor(deliveryPath, other), 2);
    }
};

QTEST_GUILESS_MAIN(HistoryWriterTest)
#include "test_history_writer.moc"
