#include "StoreFixtureFile.h"
#include "scrobble/HistoryWriter.h"

#include <QEventLoop>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <memory>
#include <stdexcept>

namespace {
class WriterFixture final {
public:
    WriterFixture() : writer(StoreFixtureFile::at(directory.filePath(QStringLiteral("history.sqlite")))) {}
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
};

QTEST_GUILESS_MAIN(HistoryWriterTest)
#include "test_history_writer.moc"
