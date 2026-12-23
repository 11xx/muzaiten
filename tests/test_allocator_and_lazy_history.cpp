#include "app/AppPaths.h"
#include "core/AllocatorTuning.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/Cbor.h"
#include "musicdata/TypeId.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QtTest>

#include <filesystem>
#include <optional>
#include <string>

class StoreFixtureFile {
public:
    static StoreFile make(const QString &path) { return StoreFile(path.toStdString()); }
};

namespace {

int countOpenFdsMatching(const QString &canonicalPath)
{
    int count = 0;
    const QDir fdDir(QStringLiteral("/proc/self/fd"));
    const QStringList entries = fdDir.entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
    for (const QString &entry : entries) {
        const QString target = QFile::symLinkTarget(fdDir.filePath(entry));
        if (target == canonicalPath) {
            ++count;
        }
    }
    return count;
}

bool mapsContainPath(const QString &canonicalPath)
{
    QFile maps(QStringLiteral("/proc/self/maps"));
    if (!maps.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QByteArray needle = canonicalPath.toUtf8();
    while (!maps.atEnd()) {
        const QByteArray line = maps.readLine().trimmed();
        if (line.endsWith(needle)
            && (line.size() == needle.size() || line.at(line.size() - needle.size() - 1) == ' ')) {
            return true;
        }
    }
    return false;
}

} // namespace

class AllocatorAndLazyHistoryTest final : public QObject {
    Q_OBJECT

private slots:
    void allocatorConfiguredAndReclaims()
    {
        muzaiten::AllocatorTuning::configureProcess();
#if defined(MUZAITEN_HAVE_MIMALLOC)
        QCOMPARE(QString::fromLatin1(muzaiten::AllocatorTuning::activeAllocatorName().data(),
                                     static_cast<qsizetype>(muzaiten::AllocatorTuning::activeAllocatorName().size())),
                 QStringLiteral("mimalloc"));
#elif defined(MUZAITEN_HAVE_JEMALLOC)
        QCOMPARE(QString::fromLatin1(muzaiten::AllocatorTuning::activeAllocatorName().data(),
                                     static_cast<qsizetype>(muzaiten::AllocatorTuning::activeAllocatorName().size())),
                 QStringLiteral("jemalloc"));
#else
        QCOMPARE(QString::fromLatin1(muzaiten::AllocatorTuning::activeAllocatorName().data(),
                                     static_cast<qsizetype>(muzaiten::AllocatorTuning::activeAllocatorName().size())),
                 QStringLiteral("system"));
#endif
        std::vector<QByteArray> chunks;
        chunks.reserve(64);
        for (int i = 0; i < 64; ++i) {
            chunks.emplace_back(256 * 1024, static_cast<char>(i));
        }
        chunks.clear();
        chunks.shrink_to_fit();
        muzaiten::AllocatorTuning::reclaimUnusedMemory();
    }

    void scrobbleDeliveryIsolatesSiblingTransactions()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString dbPath = temp.filePath(QStringLiteral("scrobble-delivery.sqlite"));
        const QString dbPath2 = temp.filePath(QStringLiteral("scrobble-delivery-other.sqlite"));
        const StoreFile file = StoreFixtureFile::make(dbPath);
        const StoreFile file2 = StoreFixtureFile::make(dbPath2);
        QString canonical;
        {
            ScrobbleDeliveryStore first({file, QStringLiteral("gen-a"), false});
            QVERIFY2(first.isOpen(), qPrintable(first.lastError()));
            canonical = QFileInfo(dbPath).canonicalFilePath();
            QCOMPARE(countOpenFdsMatching(canonical), 1);

            ScrobbleDeliveryStore second({file, QStringLiteral("gen-b"), false});
            QVERIFY2(second.isOpen(), qPrintable(second.lastError()));
            ScrobbleDeliveryStore third({file, ScrobbleDeliveryStore::legacyGeneration, true});
            QVERIFY2(third.isOpen(), qPrintable(third.lastError()));

            // Sibling stores pointing at the same file on the same thread must
            // hold isolated SQLite transactions: a readUnsentBatch (BEGIN DEFERRED
            // + ROLLBACK) on `second` must neither collide with nor roll back an
            // open BEGIN IMMEDIATE write transaction on `first`.
            QVERIFY2(first.beginBatch(), qPrintable(first.lastError()));
            QVERIFY2(first.setMetaValue(QStringLiteral("k"), QStringLiteral("va")), qPrintable(first.lastError()));
            const auto unsent = second.readUnsentBatch(ListenHistoryStore::ListenBrainz, 10);
            QVERIFY2(unsent.has_value(), unsent ? "" : qPrintable(unsent.error()));
            QVERIFY2(first.commitBatch(), qPrintable(first.lastError()));

            QVERIFY(second.setMetaValue(QStringLiteral("k"), QStringLiteral("vb")));
            QCOMPARE(first.metaValue(QStringLiteral("k")), QStringLiteral("va"));
            QCOMPARE(second.metaValue(QStringLiteral("k")), QStringLiteral("vb"));
            first.releaseCacheMemory();

            // Heap allocation/reuse churn must never collide connection names
            // or evict a live handle for another path.
            for (int i = 0; i < 16; ++i) {
                auto ephemeralA = std::make_unique<ScrobbleDeliveryStore>(
                    ScrobbleDeliveryPath{file, QStringLiteral("gen-churn-a"), false});
                QVERIFY(ephemeralA->isOpen());
                ephemeralA.reset();
                auto ephemeralB = std::make_unique<ScrobbleDeliveryStore>(
                    ScrobbleDeliveryPath{file2, QStringLiteral("gen-churn-b"), false});
                QVERIFY(ephemeralB->isOpen());
                QVERIFY(ephemeralB->setMetaValue(QStringLiteral("churn"), QString::number(i)));
                QCOMPARE(first.metaValue(QStringLiteral("k")), QStringLiteral("va"));
            }
        }
        QCOMPARE(countOpenFdsMatching(canonical), 0);
    }

    void historyStoreNoMmapAndLazyIdleCloseReopen()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QByteArray prevIdle = qgetenv("MZT_HISTORY_IDLE_CLOSE_MS");
        qputenv("MZT_HISTORY_IDLE_CLOSE_MS", "60");
        const auto restoreEnv = qScopeGuard([&] {
            if (prevIdle.isNull()) qunsetenv("MZT_HISTORY_IDLE_CLOSE_MS");
            else qputenv("MZT_HISTORY_IDLE_CLOSE_MS", prevIdle);
        });

        using namespace muzaiten::domain;
        AppPaths::Profile profile;
        profile.root = temp.path().toStdString();
        profile.data = temp.filePath(QStringLiteral("data")).toStdString();
        profile.state = temp.filePath(QStringLiteral("state")).toStdString();
        profile.cache = temp.filePath(QStringLiteral("cache")).toStdString();
        profile.config = temp.filePath(QStringLiteral("config")).toStdString();
        QDir().mkpath(QString::fromStdString(profile.data));
        QDir().mkpath(QString::fromStdString(profile.state));
        QDir().mkpath(QString::fromStdString(profile.cache));
        QDir().mkpath(QString::fromStdString(profile.config));

        const auto generation = GenerationId::mint();
        const auto historyPath = HistoryPath::checked(profile, generation);
        QVERIFY2(historyPath.has_value(), historyPath ? "" : historyPath.error().detail.c_str());

        bool ready = false;
        bool ok = false;
        DomainCoordinator coordinator(*historyPath, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            ready = true;
            ok = res.has_value();
        });
        bool closed = false;
        const auto closeCoordinator = qScopeGuard([&] {
            if (!closed) {
                coordinator.close([&] { closed = true; });
                (void)QTest::qWaitFor([&] { return closed; }, 10000);
            }
        });
        QVERIFY(QTest::qWaitFor([&] { return ready; }, 10000));
        QVERIFY(ok);

        const QString historyFile = QStringLiteral("%1/generations/%2/history.sqlite")
            .arg(QString::fromStdString(profile.data), QString::fromStdString(generation.text()));
        const QString canonicalHistory = QFileInfo(historyFile).canonicalFilePath();
        QVERIFY(!canonicalHistory.isEmpty());
        QVERIFY2(!mapsContainPath(canonicalHistory), "history.sqlite should not be memory-mapped");

        // After idle timeout, the History writer lane closes history.sqlite cleanly.
        QVERIFY(QTest::qWaitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        // Subsequent History write lazily reopens history.sqlite and succeeds.
        HistoryRuntimeRecord event{
            muzaiten::musicdata::TypeId::mint("play").format(),
            "play-event/1",
            std::string("{\"path\":\"/synthetic/a.flac\",\"outcome\":\"finished\",\"started\":1700000000,\"played_ms\":180000,\"duration_ms\":180000}")
        };
        bool wrote = false;
        bool writeOk = false;
        std::string writeErr;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(event), [&](CoreResult<void> res) {
            wrote = true;
            writeOk = res.has_value();
            if (!res) writeErr = res.error().detail;
        });
        QVERIFY(req.has_value());
        QVERIFY(QTest::qWaitFor([&] { return wrote; }, 10000));
        QVERIFY2(writeOk, writeErr.c_str());
        QVERIFY(!mapsContainPath(canonicalHistory));

        // And closes idle again after the write settles.
        QVERIFY(QTest::qWaitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        // ListenCommand (scrobble + native listen history) must also lazily reopen
        // HistoryStore after idle-close AND after explicit releaseIdleMemory().
        const auto submitListenAfterClose = [&](const char *title) {
            using namespace muzaiten::musicdata;
            Value::Map at;
            at.emplace_back(Value{std::string("anchor")}, Value{std::string("start")});
            at.emplace_back(Value{std::string("precision")}, Value{std::string("second")});
            at.emplace_back(Value{std::string("utc")}, Value{static_cast<std::uint64_t>(1700000123000ULL)});
            Value::Map display;
            display.emplace_back(Value{std::string("artist")}, Value{std::string("Test Artist")});
            display.emplace_back(Value{std::string("duration_ms")}, Value{static_cast<std::uint64_t>(180000ULL)});
            display.emplace_back(Value{std::string("title")}, Value{std::string(title)});
            ListenCommand listen;
            listen.id = TypeId::mint("listen").format();
            listen.at = encodeRecord(Value{std::move(at)});
            listen.display = encodeRecord(Value{std::move(display)});
            listen.snapshot = QByteArrayLiteral("{\"title\":\"Lazy Listen\",\"artist\":\"Test Artist\",\"durationMs\":180000}");
            bool done = false;
            bool okListen = false;
            std::string errListen;
            auto reqListen = coordinator.submit(coordinator.aliveToken(), std::move(listen), [&](CoreResult<NativeListenOutcome> res) {
                done = true;
                okListen = res.has_value();
                if (!res) errListen = res.error().detail;
            });
            QVERIFY(reqListen.has_value());
            QVERIFY(QTest::qWaitFor([&] { return done; }, 10000));
            QVERIFY2(okListen, errListen.c_str());
        };
        submitListenAfterClose("After Idle Timeout");
        QVERIFY(QTest::qWaitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));
        coordinator.releaseIdleMemory();
        submitListenAfterClose("After Release Idle Memory");
        QVERIFY(QTest::qWaitFor([&] { return countOpenFdsMatching(canonicalHistory) == 0; }, 5000));

        coordinator.close([&] { closed = true; });
        QVERIFY(QTest::qWaitFor([&] { return closed; }, 10000));
        QCOMPARE(countOpenFdsMatching(canonicalHistory), 0);
    }
};

QTEST_MAIN(AllocatorAndLazyHistoryTest)
#include "test_allocator_and_lazy_history.moc"
