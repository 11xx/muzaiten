#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private
#include "app/AppPaths.h"
#include "core/Artist.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "db/PlaylistDatabase.h"
#include "ipc/IpcServer.h"
#include "mpris/MprisService.h"
#include "player/PlayerCore.h"
#include "reco/RadioSession.h"
#include "scrobble/PlayEventRecorder.h"
#include "scrobble/ScrobbleDestination.h"
#include "ui/AlbumArtView.h"
#include "ui/AlbumGrid.h"
#include "ui/ArtistSidebar.h"
#include "ui/FileExplorerView.h"
#include "ui/MusicExplorerView.h"
#include "ui/PanelSearchController.h"
#include "ui/PlaylistView.h"
#include "ui/QueueSnapshotStore.h"
#include "ui/QueueStore.h"
#include "ui/QueueScreen.h"
#include "ui/QueueTable.h"
#include "ui/SelectionColors.h"
#include "ui/StopAfterDialog.h"
#include "ui/TrackTable.h"
#include "ui/SearchView.h"
#include "search/IndexCache.h"
#include "search/SearchWorker.h"

#define private public
#include "ui/MainWindow.h"
#include "ui/PlayerBar.h"
#include "ui/RightSidebar.h"
#undef private

#include <QApplication>
#include <QEventLoop>
#include <functional>
#include <QDataStream>
#include <algorithm>
#include <QDateTime>
#include <QElapsedTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileDialog>
#include <QFontMetrics>
#include <QJsonArray>
#include <QJsonDocument>
#include <QAction>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLayout>
#include <QProgressBar>
#include <QLocalSocket>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QScopeGuard>
#include <QSet>
#include <QStatusBar>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSpinBox>
#include <QSystemTrayIcon>
#include <QTableView>
#include <QVBoxLayout>
#include <QTemporaryDir>
#include <QTreeWidget>
#include <QTimer>
#include <QToolButton>
#include <QUuid>
#include <QtTest/QtTest>

#include <QPushButton>

#include <optional>

#include "AudioDeviceFixtures.h"
#include "FingerprintCursorFixture.h"
#include "SemanticDescendantFixture.h"
#include "RuntimeFixture.h"
#include "runtime/AnalysisService.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "playback/DirectDeviceResolver.h"
#include "playback/PlaybackProfileJson.h"

Q_DECLARE_METATYPE(Search::ScoredResult)
Q_DECLARE_METATYPE(QVector<Search::ScoredResult>)

namespace {

QString navigationStateTemplate()
{
    const QString evidenceRoot = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    return QDir(evidenceRoot.isEmpty() ? QDir::tempPath() : evidenceRoot)
        .filePath(QStringLiteral("navigation-XXXXXX"));
}

bool writeFixtureFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

QJsonObject readFixtureObject(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject{};
}

QJsonObject semanticStatusFixture(bool audioOnly = true, bool conversion = false)
{
    QJsonObject model{
        {QStringLiteral("source"), QStringLiteral("https://example.org/model")},
        {QStringLiteral("license"), QStringLiteral("CC0-1.0")},
        {QStringLiteral("approximate_bytes"), 790'000'000},
        {QStringLiteral("converted_approximate_bytes"), conversion ? 900'000'000 : 790'000'000},
        {QStringLiteral("cache_path"), QStringLiteral("/isolated/model-cache")},
        {QStringLiteral("sha256"), QString(64, QLatin1Char('a'))},
    };
    if (audioOnly) model.insert(QStringLiteral("audio_component_approximate_bytes"), 285'000'000);
    return {{QStringLiteral("state"), QStringLiteral("provider-ready")},
            {QStringLiteral("provider_path"), QStringLiteral("/isolated/provider")},
            {QStringLiteral("provider_source"), QStringLiteral("saved")},
            {QStringLiteral("provider"), QJsonObject{{QStringLiteral("model"), model}}}};
}

struct SemanticProcessState {
    bool exists = false;
    bool active = false;
    bool modelRunning = false;
    QProcess::ProcessState state = QProcess::NotRunning;
    qint64 pid = 0;
    int timeoutMs = -1;
    int processCount = 0;
};

class SemanticFrontend final {
public:
    bool start()
    {
        if (!runtime.start()) return false;
        if (reader) return true;
        const auto &environment = runtime.client().environment();
        const LibraryReader::Paths paths{environment.libraryPath, environment.playlistPath,
                                          environment.historyPath, environment.featuresPath};
        reader = std::make_unique<LibraryReader>(paths);
        writer = std::make_unique<LibraryWriter>(paths);
        artwork = std::make_unique<ArtworkCache>(QDir(AppPaths::cacheDir()).filePath(QStringLiteral("artwork.sqlite")));
        return true;
    }
    ~SemanticFrontend()
    {
        bool readerStopped = !reader;
        bool writerStopped = !writer;
        bool artworkStopped = !artwork;
        QObject context;
        if (reader) {
            QObject::connect(reader.get(), &LibraryReader::stopped, &context, [&] { readerStopped = true; });
            reader->stop();
        }
        if (writer) {
            QObject::connect(writer.get(), &LibraryWriter::stopped, &context, [&] { writerStopped = true; });
            writer->stop();
        }
        if (artwork) {
            QObject::connect(artwork.get(), &ArtworkCache::stopped, &context, [&] { artworkStopped = true; });
            artwork->beginShutdown();
        }
        if (!QTest::qWaitFor([&] { return readerStopped && writerStopped && artworkStopped; }, 10000))
            QTest::qFail("The semantic frontend workers did not stop", __FILE__, __LINE__);
    }
    std::unique_ptr<MainWindow> makeWindow()
    {
        const auto &environment = runtime.client().environment();
        return std::make_unique<MainWindow>(&runtime.client(), reader.get(), writer.get(),
            environment.stateSettings.get(), environment.librarySettings.get(), artwork.get());
    }
    SettingsMirror *settings() { return runtime.client().environment().stateSettings.get(); }
    QString settingsPath() { return runtime.client().environment().settingsPath.path(); }
    QString featuresPath() { return runtime.client().environment().featuresPath; }
    SemanticProcessState processState(quint64 generation = 0)
    {
        struct Reply { bool done = false; std::optional<SemanticProcessState> value; };
        const auto reply = std::make_shared<Reply>();
        runtime.client().queryValue(&runtime.client(), [generation](AppCore &core) {
            SemanticProcessState value;
            auto *service = core.analysisService();
            value.active = service->semanticStatusRunning(generation);
            value.modelRunning = service->modelRunning();
            const auto processes = service->findChildren<QProcess *>(QStringLiteral("semantic.status.process"));
            value.processCount = processes.size();
            for (auto *process : processes) {
                if (generation != 0 && process->property("generation").toULongLong() != generation) continue;
                value.exists = true;
                value.state = process->state();
                value.pid = process->processId();
                if (auto *timeout = process->findChild<QTimer *>(QStringLiteral("semantic.status.timeout")))
                    value.timeoutMs = timeout->interval();
                break;
            }
            return value;
        }, [reply](Async::Result<SemanticProcessState> result) {
            if (result.ok()) reply->value = *result.value;
            reply->done = true;
        });
        if (!QTest::qWaitFor([reply] { return reply->done; }, 10000) || !reply->value) {
            QTest::qFail("The runtime did not answer the semantic process query", __FILE__, __LINE__);
            return {};
        }
        return *reply->value;
    }
    bool hasSemanticProcess(quint64 generation) { return processState(generation).active; }
    bool processesEmpty() { return processState().processCount == 0; }
    bool expire(quint64 generation, bool emitTimeout = false)
    {
        struct Reply { bool done = false; bool found = false; };
        const auto reply = std::make_shared<Reply>();
        runtime.client().queryValue(&runtime.client(), [generation, emitTimeout](AppCore &core) {
            for (auto *process : core.analysisService()->findChildren<QProcess *>(QStringLiteral("semantic.status.process"))) {
                if (process->property("generation").toULongLong() != generation) continue;
                if (auto *timeout = process->findChild<QTimer *>(QStringLiteral("semantic.status.timeout"))) {
                    if (emitTimeout) return QMetaObject::invokeMethod(timeout, "timeout", Qt::DirectConnection);
                    timeout->start(1);
                    return true;
                }
            }
            return false;
        }, [reply](Async::Result<bool> result) {
            reply->found = result.ok() && *result.value;
            reply->done = true;
        });
        return QTest::qWaitFor([reply] { return reply->done; }, 10000) && reply->found;
    }
    QProcess::ProcessState cancelWhileStarting(quint64 generation)
    {
        struct Reply { bool done = false; std::optional<QProcess::ProcessState> state; };
        const auto reply = std::make_shared<Reply>();
        runtime.client().queryValue(&runtime.client(), [generation](AppCore &core) {
            auto *service = core.analysisService();
            QProcess::ProcessState state = QProcess::NotRunning;
            for (auto *process : service->findChildren<QProcess *>(QStringLiteral("semantic.status.process"))) {
                if (process->property("generation").toULongLong() == generation) {
                    state = process->state();
                    break;
                }
            }
            service->cancelSemanticStatus(generation);
            return state;
        }, [reply](Async::Result<QProcess::ProcessState> result) {
            if (result.ok()) reply->state = *result.value;
            reply->done = true;
        });
        if (!QTest::qWaitFor([reply] { return reply->done; }, 10000) || !reply->state) {
            QTest::qFail("The runtime did not answer the startup cancellation", __FILE__, __LINE__);
            return QProcess::NotRunning;
        }
        return *reply->state;
    }
    RuntimeFixture runtime;
private:
    std::unique_ptr<LibraryReader> reader;
    std::unique_ptr<LibraryWriter> writer;
    std::unique_ptr<ArtworkCache> artwork;
};

class SemanticProcessHandle final {
public:
    SemanticProcessHandle(SemanticFrontend &frontend, quint64 generation)
        : m_frontend(frontend), m_generation(generation) {}
    bool isNull() const { return !m_frontend.processState(m_generation).exists; }
    QProcess::ProcessState state() const { return m_frontend.processState(m_generation).state; }
    quint64 generation() const { return m_generation; }
private:
    SemanticFrontend &m_frontend;
    quint64 m_generation;
};

class DelayedSemanticStatusFixture final {
public:
    DelayedSemanticStatusFixture()
        : root(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("semantic-helper")))
        , binary(QDir(root).filePath(QStringLiteral("muzaiten")))
        , savedPath(qgetenv("PATH"))
    {
    }

    ~DelayedSemanticStatusFixture() { qputenv("PATH", savedPath); }

    bool install()
    {
        if (!QDir().mkpath(root)) return false;
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json
import pathlib
import sys
import time

root = pathlib.Path(__file__).resolve().parent
args = sys.argv[2:] if sys.argv[1:2] == ["features"] else sys.argv[1:]

def record_json(path, value):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(json.dumps(value))
    temporary.replace(path)

if args[0] == "status":
    request = json.loads((root / "request.json").read_text())
    gate = root / request["id"]
    gate.mkdir(exist_ok=True)
    record_json(gate / "started.json", {"args": args})
    while not (gate / "release").exists():
        time.sleep(0.01)
    print(request["stdout"], flush=True)
    sys.exit(request["exit_code"])
if args[:2] == ["model", "download"]:
    record_json(root / "download.json", {"args": args})
    print(json.dumps({"event": "progress", "completed": 1, "total": 1}), flush=True)
    sys.exit(0)
sys.exit(2)
)PY";
        if (!writeFixtureFile(binary, script)
            || !QFile::setPermissions(binary, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        return prepare(QStringLiteral("first"));
    }

    bool prepare(const QString &id, const QJsonObject &semantic = semanticStatusFixture(),
                 int exitCode = 0, bool malformed = false)
    {
        const QString output = malformed ? QStringLiteral("invalid JSON")
            : QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("semantic"), semantic}})
                                    .toJson(QJsonDocument::Compact));
        return writeFixtureFile(QDir(root).filePath(QStringLiteral("request.json")),
            QJsonDocument(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("stdout"), output},
                                      {QStringLiteral("exit_code"), exitCode}}).toJson());
    }

    QString startedPath(const QString &id = QStringLiteral("first")) const
    {
        return QDir(root).filePath(id + QStringLiteral("/started.json"));
    }

    bool release(const QString &id = QStringLiteral("first")) const
    {
        return QDir().mkpath(QDir(root).filePath(id))
            && writeFixtureFile(QDir(root).filePath(id + QStringLiteral("/release")), {});
    }

    QString downloadPath() const { return QDir(root).filePath(QStringLiteral("download.json")); }

    const QString root;
    const QString binary;
    const QByteArray savedPath;
};

QAbstractButton *messageButton(QMessageBox *box, const QString &text)
{
    for (QAbstractButton *button : box->buttons()) {
        if (button->text() == text) return button;
    }
    return nullptr;
}

} // namespace

class SemanticStatusNavigationTest final : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        QVERIFY(m_stateRoot.isValid());
        if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_EVIDENCE_DIR")) {
            m_stateRoot.setAutoRemove(false);
            qInfo("Retained fixture: %s", qPrintable(m_stateRoot.path()));
        }
        QString testName = QString::fromLatin1(QTest::currentTestFunction());
        if (qstrlen(QTest::currentDataTag()) > 0) testName += QLatin1Char('/') + QString::fromLatin1(QTest::currentDataTag());
        const QString testStateRoot = m_stateRoot.filePath(testName);
        QVERIFY(QDir().mkpath(testStateRoot));
        qputenv("MUZAITEN_STATE_ROOT", testStateRoot.toUtf8());
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }

    void cleanup()
    {
        qunsetenv("MUZAITEN_STATE_ROOT");
        qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    void semanticStatusDescendants_data()
    {
        QTest::addColumn<QString>("action");
        for (const char *action : {"setup-cancel", "download-cancel", "timeout-setup",
                                  "timeout-download", "destroy", "close", "provider-path",
                                  "features-path", "replacement", "starting-cancel"}) {
            QTest::newRow(action) << QString::fromLatin1(action);
        }
    }

    void semanticStatusDescendants()
    {
#ifndef Q_OS_LINUX
        QSKIP("Descendant wait-status evidence requires Linux child-subreaper support");
#else
        QFETCH(QString, action);
        // A unique root per invocation: install() copies the helper binary and
        // reads provider.json, so reusing a root would fail the second data row
        // or trust a previous row's recorded PIDs.
        SemanticDescendantFixture fixture(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                              .filePath(QStringLiteral("descendants-%1").arg(
                                                  QUuid::createUuid().toString(QUuid::WithoutBraces))));
        QVERIFY(fixture.install());
        const QByteArray savedStartLatch = qgetenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH");
        const auto restoreStartLatch = qScopeGuard([&]() {
            if (savedStartLatch.isNull()) qunsetenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH");
            else qputenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH", savedStartLatch);
        });
        if (action == QLatin1String("starting-cancel")) qputenv("MUZAITEN_SEMANTIC_FIXTURE_START_LATCH", "1");
        const QVariant savedDataDir = qApp->property("muzaiten.dataDir");
        const auto restoreDataDir = qScopeGuard([&]() { qApp->setProperty("muzaiten.dataDir", savedDataDir); });
        std::unique_ptr<SemanticDescendantFixture> replacement;
        SemanticFrontend core;
        QVERIFY(core.start());
        auto window = core.makeWindow();
        const bool forDownload = action != QLatin1String("setup-cancel")
            && action != QLatin1String("timeout-setup");
        if (forDownload) window->downloadSemanticModel();
        else window->configureSemanticProvider();
        SemanticProcessHandle helper(core, window->m_semanticStatusGeneration);
        const quint64 generation = window->m_semanticStatusGeneration;
        if (action == QLatin1String("starting-cancel")) {
            QCOMPARE(core.cancelWhileStarting(generation), QProcess::Starting);
            window->cancelSemanticStatusRequest();
            QTRY_VERIFY_WITH_TIMEOUT(helper.isNull(), 2'000);
            QVERIFY(!fixture.ready());
            QVERIFY(fixture.sentinelAlive());
            QVERIFY(fixture.recordResult(0, true, true));
            return;
        }
        QVERIFY(!helper.isNull());
        QTRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 2'000);
        QTRY_VERIFY_WITH_TIMEOUT(!fixture.read(QStringLiteral("sentinel")).isEmpty(), 2'000);
        QCOMPARE(fixture.read(QStringLiteral("provider")).value(QStringLiteral("ppid")).toInteger(),
                 fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger());
        const qint64 helperPid =
            fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger();
        QCOMPARE(fixture.read(QStringLiteral("helper")).value(QStringLiteral("pgid")).toInteger(), helperPid);
        QCOMPARE(fixture.read(QStringLiteral("provider")).value(QStringLiteral("pgid")).toInteger(), helperPid);
        QVERIFY(fixture.read(QStringLiteral("sentinel")).value(QStringLiteral("pgid")).toInteger() != helperPid);
        QVERIFY(!fixture.providerExited());
        QVERIFY(fixture.sentinelAlive());
        bool heartbeat = false;
        QTimer heartbeatContext;
        QTimer::singleShot(0, &heartbeatContext, [&]() { heartbeat = true; });
        QElapsedTimer elapsed;
        elapsed.start();
        if (action.startsWith(QLatin1String("timeout-"))) {
            QCOMPARE(core.processState(window->m_semanticStatusGeneration).timeoutMs, 45'000);
            QVERIFY(core.expire(window->m_semanticStatusGeneration));
        } else if (action == QLatin1String("destroy")) {
            window.reset();
        } else if (action == QLatin1String("close")) {
            window->close();
        } else if (action == QLatin1String("provider-path")) {
            QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                                QStringLiteral("/isolated/changed-provider")));
        } else if (action == QLatin1String("features-path")) {
            qApp->setProperty("muzaiten.dataDir", fixture.root.filePath(QStringLiteral("other-data")));
        } else if (action == QLatin1String("replacement")) {
            replacement = std::make_unique<SemanticDescendantFixture>(fixture.root.filePath(QStringLiteral("replacement")));
            QVERIFY(replacement->install());
            window->configureSemanticProvider();
        } else {
            window->m_semanticStatusDialog->findChild<QDialogButtonBox *>()
                ->button(QDialogButtonBox::Cancel)->click();
        }
        const qint64 actionMs = elapsed.elapsed();
        while (elapsed.elapsed() < 1'500
               && (!heartbeat || !helper.isNull() || !fixture.providerExited())) QTest::qWait(10);
        const bool providerExited = fixture.providerExited();
        QVERIFY(fixture.recordResult(elapsed.elapsed(), helper.isNull(), heartbeat, actionMs));
        qInfo("Descendant cancellation %s: helper=%lld provider=%lld sentinel=%lld action=%lldms exit=%lldms reaped=%d status=%d",
              qPrintable(action),
              fixture.read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger(),
              fixture.read(QStringLiteral("provider")).value(QStringLiteral("pid")).toInteger(),
              fixture.read(QStringLiteral("sentinel")).value(QStringLiteral("pid")).toInteger(),
              actionMs, elapsed.elapsed(), int(providerExited), fixture.providerWaitStatus);
        QVERIFY(heartbeat);
        if (action != QLatin1String("replacement")) {
            QVERIFY2(actionMs < 500, "Cancellation must return without waiting on the provider");
        }
        QVERIFY(helper.isNull());
        QVERIFY2(providerExited, "The provider grandchild must exit and be reaped within 1500 ms");
        QVERIFY(WIFSIGNALED(fixture.providerWaitStatus));
        QCOMPARE(WTERMSIG(fixture.providerWaitStatus), SIGKILL);
        QVERIFY(fixture.sentinelAlive());
        QVERIFY(!QFile::exists(fixture.root.filePath(QStringLiteral("provider-release"))));
        QVERIFY(!QFile::exists(fixture.root.filePath(QStringLiteral("download.json"))));
        if (window != nullptr && !action.startsWith(QLatin1String("timeout-"))) {
            QVERIFY(window->m_semanticStatusGeneration != generation);
        }
        if (replacement != nullptr) {
            QTRY_VERIFY_WITH_TIMEOUT(replacement->ready(), 2'000);
            const qint64 replacementHelperPid =
                replacement->read(QStringLiteral("helper")).value(QStringLiteral("pid")).toInteger();
            QCOMPARE(replacement->read(QStringLiteral("helper")).value(QStringLiteral("pgid")).toInteger(),
                     replacementHelperPid);
            QCOMPARE(replacement->read(QStringLiteral("provider")).value(QStringLiteral("pgid")).toInteger(),
                     replacementHelperPid);
            QVERIFY(!replacement->providerExited());
            QVERIFY(replacement->sentinelAlive());
            SemanticProcessHandle newHelper(core, window->m_semanticStatusGeneration);
            QVERIFY(!newHelper.isNull());
            window->finishSemanticStatusRequest(generation, true, semanticStatusFixture(), {});
            QVERIFY(core.hasSemanticProcess(newHelper.generation()));
            QCOMPARE(window->m_semanticStatusGeneration, newHelper.generation());
            window->cancelSemanticStatusRequest();
            QTRY_VERIFY_WITH_TIMEOUT(newHelper.isNull(), 1'500);
            QTRY_VERIFY_WITH_TIMEOUT(replacement->providerExited(), 1'500);
            QVERIFY(replacement->sentinelAlive());
        }
#endif
    }

    void semanticStatusHeartbeat_data()
    {
        QTest::addColumn<bool>("forDownload");
        QTest::newRow("setup") << false;
        QTest::newRow("download") << true;
    }

    void semanticStatusHeartbeat()
    {
        QFETCH(bool, forDownload);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        QCOMPARE(window.resolveMuzaitenIndexBinary(), fixture.binary);
        bool heartbeat = false;
        QTimer::singleShot(0, &window, [&]() { heartbeat = true; });
        if (forDownload) window.downloadSemanticModel();
        else window.configureSemanticProvider();
        QVERIFY(core.hasSemanticProcess(window.m_semanticStatusGeneration));
        QCOMPARE(core.processState(window.m_semanticStatusGeneration).timeoutMs, 45'000);
        auto *waiting = window.m_semanticStatusDialog.data();
        QVERIFY(waiting != nullptr && waiting->isVisible());
        QCOMPARE(waiting->objectName(), QStringLiteral("semantic.status.waiting"));
        QVERIFY(waiting->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Cancel) != nullptr);
        QTRY_VERIFY(heartbeat);
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(!QFileInfo::exists(QDir(fixture.root).filePath(QStringLiteral("first/release"))));
        QVERIFY(core.hasSemanticProcess(window.m_semanticStatusGeneration));
        QCOMPARE(readFixtureObject(fixture.startedPath()).value(QStringLiteral("args")).toArray(),
                 (QJsonArray{QStringLiteral("status"), QStringLiteral("--semantic-only"),
                             QStringLiteral("--state"), core.settingsPath(), QStringLiteral("--json")}));
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        QVERIFY(fixture.release());
        const QString resultName = forDownload ? QStringLiteral("semantic.model.consent")
                                               : QStringLiteral("semantic.provider.setup");
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == resultName);
        QVERIFY(!core.hasSemanticProcess(window.m_semanticStatusGeneration));
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        window.cancelSemanticStatusRequest();
        QTRY_VERIFY(core.processesEmpty());
    }

    void semanticStatusRealHelperWithoutFeatureStore_data()
    {
        QTest::addColumn<bool>("forDownload");
        QTest::newRow("setup") << false;
        QTest::newRow("download") << true;
    }

    // The real native helper with a synthetic provider, before any analysis
    // has created a feature store: setup and the download consent still get
    // the provider's status, and canceling downloads nothing.
    void semanticStatusRealHelperWithoutFeatureStore()
    {
        QFETCH(bool, forDownload);
        const QString root = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("real-helper"));
        const QString helper = QDir(root).filePath(QStringLiteral("muzaiten"));
        const QString provider = QDir(root).filePath(QStringLiteral("provider"));
        QVERIFY(QDir().mkpath(root));
        const QString featuresBinary = qEnvironmentVariable("MUZAITEN_BINARY");
        QVERIFY2(QFileInfo(featuresBinary).isExecutable(), "Set MUZAITEN_BINARY to the built native helper");
        QVERIFY(QFile::link(featuresBinary, helper));
        QVERIFY(writeFixtureFile(provider, R"PY(#!/usr/bin/env python3
import json
import pathlib
import sys

here = pathlib.Path(__file__).resolve().parent
request = json.loads(sys.stdin.readline())
with open(here / "provider.log", "a") as log:
    log.write(json.dumps(request) + "\n")
operation = request["operation"]
result = {"capability": "clap", "protocol_versions": [1], "provider_version": "synthetic",
          "feature_revision": "synthetic-revision"}
if operation == "status":
    result.update(model={"present": False, "valid": False, "components": [], "source": "synthetic-source",
                         "license": "synthetic-license", "approximate_bytes": 1000000, "sha256": "0" * 64,
                         "cache_path": str(here / "model-cache")},
                  model_extra_installed=True, device="cpu")
elif operation != "capabilities":
    print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "error",
                      "code": "unsupported", "message": operation}), flush=True)
    sys.exit(2)
print(json.dumps({"protocol_version": 1, "request_id": request["request_id"], "event": "result",
                  "result": result}), flush=True)
)PY"));
        QVERIFY(QFile::setPermissions(provider, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        const QByteArray savedPath = qgetenv("PATH");
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        qputenv("MUZAITEN_FEATURES_CLAP", provider.toUtf8());
        const auto restore = qScopeGuard([&savedPath]() {
            qputenv("PATH", savedPath);
            qunsetenv("MUZAITEN_FEATURES_CLAP");
        });
        const auto requests = [&root]() {
            QList<QJsonObject> result;
            QFile log(QDir(root).filePath(QStringLiteral("provider.log")));
            if (log.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : log.readAll().split('\n')) {
                    if (!line.trimmed().isEmpty()) result << QJsonDocument::fromJson(line).object();
                }
            }
            return result;
        };

        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        QCOMPARE(window.resolveMuzaitenIndexBinary(), helper);
        QVERIFY(!QFileInfo::exists(core.featuresPath()));
        if (forDownload) window.downloadSemanticModel();
        else window.configureSemanticProvider();
        const QString resultName = forDownload ? QStringLiteral("semantic.model.consent")
                                               : QStringLiteral("semantic.provider.setup");
        QTRY_VERIFY_WITH_TIMEOUT(window.m_semanticStatusDialog != nullptr
                                     && window.m_semanticStatusDialog->objectName() == resultName, 15'000);
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        if (forDownload) QVERIFY2(box->text().contains(QStringLiteral("synthetic-source")), qPrintable(box->text()));
        else QCOMPARE(box->text(), QStringLiteral("model-missing"));
        bool statusSeen = false;
        for (const QJsonObject &request : requests()) {
            if (request.value(QStringLiteral("operation")).toString() == QLatin1String("status")) {
                statusSeen = true;
                QVERIFY(!request.value(QStringLiteral("parameters")).toObject().contains(QStringLiteral("features")));
            }
        }
        QVERIFY(statusSeen);
        window.cancelSemanticStatusRequest();
        QTRY_VERIFY(core.processesEmpty());
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        for (const QJsonObject &request : requests()) {
            const QString operation = request.value(QStringLiteral("operation")).toString();
            QVERIFY2(operation == QLatin1String("capabilities") || operation == QLatin1String("status"),
                     qPrintable(operation));
        }
        QVERIFY(!QFileInfo::exists(core.featuresPath()));
    }

    void semanticStatusSetupResults_data()
    {
        QTest::addColumn<QString>("outcome");
        for (const char *outcome : {"success", "exit-error", "malformed", "timeout", "failed-start"}) {
            QTest::newRow(outcome) << QString::fromLatin1(outcome);
        }
    }

    void semanticStatusSetupResults()
    {
        QFETCH(QString, outcome);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), semanticStatusFixture(),
                                outcome == QLatin1String("exit-error") ? 7 : 0,
                                outcome == QLatin1String("malformed")));
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(writeFixtureFile(fixture.binary, "#!/nonexistent-semantic-interpreter\n"));
        }
        SemanticFrontend core;
        QVERIFY(core.start());
        QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                            QStringLiteral("/configured/provider")));
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        window.configureSemanticProvider();
        SemanticProcessHandle process(core, window.m_semanticStatusGeneration);
        if (outcome != QLatin1String("failed-start")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
            if (outcome == QLatin1String("timeout")) {
                QCOMPARE(core.processState(window.m_semanticStatusGeneration).timeoutMs, 45'000);
                QVERIFY(core.expire(window.m_semanticStatusGeneration, true));
            } else {
                QVERIFY(fixture.release());
            }
        }
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.provider.setup"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        const bool success = outcome == QLatin1String("success");
        QCOMPARE(box->text(), success ? QStringLiteral("provider-ready")
                                     : QStringLiteral("Provider status unavailable"));
        QVERIFY(box->informativeText().contains(QStringLiteral("Configured path: /configured/provider")));
        QVERIFY(box->informativeText().contains(success ? QStringLiteral("Resolved path: /isolated/provider")
                                                       : QStringLiteral("Resolved path: none")));
        QVERIFY(box->informativeText().contains(success ? QStringLiteral("Discovery source: saved")
                                                       : QStringLiteral("Discovery source: none")));
        if (outcome == QLatin1String("timeout")) {
            QVERIFY(box->informativeText().contains(QStringLiteral("timed out after 45 seconds")));
        }
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(box->informativeText().contains(QStringLiteral("Could not start")));
        }
        QVERIFY(!box->informativeText().contains(QChar(0x2014)));
        QVERIFY(box->detailedText().contains(QStringLiteral("uv tool install 'muzaiten-features-clap[model]'")));
        QVERIFY(messageButton(box, QStringLiteral("Choose executable…")) != nullptr);
        auto *automatic = messageButton(box, QStringLiteral("Use automatic discovery"));
        QVERIFY(automatic != nullptr);
        QTRY_VERIFY(process.isNull());
        automatic->click();
        QVERIFY(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")).isEmpty());
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusSetupExecutableChoice_data()
    {
        QTest::addColumn<bool>("supersede");
        QTest::newRow("save") << false;
        QTest::newRow("superseded-picker") << true;
    }

    void semanticStatusSetupExecutableChoice()
    {
        QFETCH(bool, supersede);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        window.configureSemanticProvider();
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(fixture.release());
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.provider.setup"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        auto *choose = messageButton(box, QStringLiteral("Choose executable…"));
        QVERIFY(choose != nullptr);
        choose->click();
        auto *picker = qobject_cast<QFileDialog *>(window.m_semanticStatusDialog.data());
        QVERIFY(picker != nullptr);
        if (supersede) {
            QVERIFY(fixture.prepare(QStringLiteral("second")));
            window.downloadSemanticModel();
            emit picker->fileSelected(fixture.binary);
            QVERIFY(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")).isEmpty());
            QVERIFY(core.hasSemanticProcess(window.m_semanticStatusGeneration));
            window.cancelSemanticStatusRequest();
        } else {
            picker->selectFile(fixture.binary);
            QVERIFY(QMetaObject::invokeMethod(picker, "accept", Qt::DirectConnection));
            QCOMPARE(core.settings()->setting(QStringLiteral("analysis.semantic.providerPath")), fixture.binary);
            QVERIFY(!window.m_semanticStatusPathTimer->isActive());
        }
    }

    void semanticStatusDownloadConsent_data()
    {
        QTest::addColumn<bool>("offerAudio");
        QTest::addColumn<bool>("conversion");
        QTest::addColumn<QString>("components");
        QTest::newRow("full-bundle") << true << false << QStringLiteral("full");
        QTest::newRow("audio-bundle") << true << false << QStringLiteral("audio");
        QTest::newRow("conversion") << true << true << QStringLiteral("full");
        QTest::newRow("legacy-provider") << false << false << QStringLiteral("full");
    }

    void semanticStatusDownloadConsent()
    {
        QFETCH(bool, offerAudio);
        QFETCH(bool, conversion);
        QFETCH(QString, components);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), semanticStatusFixture(offerAudio, conversion)));
        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        window.downloadSemanticModel();
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QVERIFY(fixture.release());
        QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                    && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
        auto *box = qobject_cast<QMessageBox *>(window.m_semanticStatusDialog.data());
        QVERIFY(box != nullptr);
        const QString consent = box->text();
        QVERIFY(consent.contains(QStringLiteral("Source: https://example.org/model")));
        QVERIFY(consent.contains(QStringLiteral("License: CC0-1.0")));
        QVERIFY(consent.contains(QStringLiteral("Download size: about 790 MB")));
        QCOMPARE(consent.contains(QStringLiteral("Conversion adds about 900 MB")), conversion);
        QCOMPARE(consent.contains(QStringLiteral("Audio only: about 285 MB")), offerAudio);
        QVERIFY(consent.contains(QStringLiteral("Cache: /isolated/model-cache")));
        QVERIFY(consent.contains(QStringLiteral("SHA-256: ") + QString(64, QLatin1Char('a'))));
        QVERIFY(!consent.contains(QChar(0x2014)));
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        auto *button = offerAudio ? messageButton(box, components == QLatin1String("audio")
                ? QStringLiteral("Audio only") : QStringLiteral("Full model"))
            : box->button(QMessageBox::Yes);
        QVERIFY(button != nullptr);
        button->click();
        QTRY_VERIFY(QFileInfo::exists(fixture.downloadPath()));
        QCOMPARE(readFixtureObject(fixture.downloadPath()).value(QStringLiteral("args")).toArray(),
                 (QJsonArray{QStringLiteral("model"), QStringLiteral("download"),
                             QStringLiteral("--state"), core.settingsPath(),
                             QStringLiteral("--features"), core.featuresPath(),
                             QStringLiteral("--components"), components, QStringLiteral("--progress=jsonl")}));
        QTRY_VERIFY(!core.processState().modelRunning);
        QTRY_COMPARE(window.statusBar()->currentMessage(), QStringLiteral("Semantic model is ready"));
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusDownloadFailures_data()
    {
        QTest::addColumn<QString>("outcome");
        for (const char *outcome : {"no-model", "exit-error", "malformed", "timeout", "failed-start"}) {
            QTest::newRow(outcome) << QString::fromLatin1(outcome);
        }
    }

    void semanticStatusDownloadFailures()
    {
        QFETCH(QString, outcome);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        QVERIFY(fixture.prepare(QStringLiteral("first"), {},
                                outcome == QLatin1String("exit-error") ? 7 : 0,
                                outcome == QLatin1String("malformed")));
        if (outcome == QLatin1String("failed-start")) {
            QVERIFY(writeFixtureFile(fixture.binary, "#!/nonexistent-semantic-interpreter\n"));
        }
        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        window.downloadSemanticModel();
        SemanticProcessHandle process(core, window.m_semanticStatusGeneration);
        if (outcome != QLatin1String("failed-start")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
            if (outcome == QLatin1String("timeout")) {
                QVERIFY(core.expire(window.m_semanticStatusGeneration, true));
            } else {
                QVERIFY(fixture.release());
            }
        }
        QTRY_VERIFY(!core.hasSemanticProcess(window.m_semanticStatusGeneration));
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("open Semantic provider setup")));
        if (outcome == QLatin1String("timeout")) {
            QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("timed out after 45 seconds")));
        }
        QTRY_VERIFY(process.isNull());
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
    }

    void semanticStatusPathWatchCancels_data()
    {
        QTest::addColumn<bool>("atConsent");
        QTest::newRow("preflight") << false;
        QTest::newRow("consent") << true;
    }

    void semanticStatusPathWatchCancels()
    {
        QFETCH(bool, atConsent);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        SemanticFrontend core;
        QVERIFY(core.start());
        auto windowOwner = core.makeWindow();
        MainWindow &window = *windowOwner;
        window.downloadSemanticModel();
        const quint64 generation = window.m_semanticStatusGeneration;
        SemanticProcessHandle process(core, window.m_semanticStatusGeneration);
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        if (atConsent) {
            QVERIFY(fixture.release());
            QTRY_VERIFY(window.m_semanticStatusDialog != nullptr
                        && window.m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
        }
        QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                            QStringLiteral("/changed/provider")));
        QTRY_VERIFY(window.m_semanticStatusGeneration != generation);
        QVERIFY(window.m_semanticStatusDialog == nullptr);
        QVERIFY(!core.hasSemanticProcess(window.m_semanticStatusGeneration));
        QVERIFY(!window.m_semanticStatusPathTimer->isActive());
        QVERIFY(fixture.release());
        QTRY_VERIFY(process.isNull());
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
    }

    void semanticStatusStaleDownload_data()
    {
        QTest::addColumn<bool>("atConsent");
        QTest::addColumn<QString>("action");
        for (bool atConsent : {false, true}) {
            for (const char *action : {"cancel", "setup", "download", "provider-path", "features-path",
                                       "binary-path", "close", "destroy"}) {
                const QByteArray tag = QByteArray(atConsent ? "consent-" : "preflight-") + action;
                QTest::newRow(tag.constData()) << atConsent << QString::fromLatin1(action);
            }
        }
    }

    void semanticStatusStaleDownload()
    {
        QFETCH(bool, atConsent);
        QFETCH(QString, action);
        DelayedSemanticStatusFixture fixture;
        QVERIFY(fixture.install());
        const QVariant savedDataDir = qApp->property("muzaiten.dataDir");
        const auto restoreDataDir = qScopeGuard([&]() { qApp->setProperty("muzaiten.dataDir", savedDataDir); });
        SemanticFrontend core;
        QVERIFY(core.start());
        auto window = core.makeWindow();
        window->downloadSemanticModel();
        const quint64 oldGeneration = window->m_semanticStatusGeneration;
        SemanticProcessHandle oldProcess(core, window->m_semanticStatusGeneration);
        QTRY_VERIFY(QFileInfo::exists(fixture.startedPath()));
        QPointer<QAbstractButton> staleAccept;
        if (atConsent) {
            QVERIFY(fixture.release());
            QTRY_VERIFY(window->m_semanticStatusDialog != nullptr
                        && window->m_semanticStatusDialog->objectName() == QLatin1String("semantic.model.consent"));
            auto *box = qobject_cast<QMessageBox *>(window->m_semanticStatusDialog.data());
            QVERIFY(box != nullptr);
            staleAccept = messageButton(box, QStringLiteral("Full model"));
            QVERIFY(staleAccept != nullptr);
        }
        if (action == QLatin1String("cancel")) {
            if (atConsent) window->m_semanticStatusDialog->reject();
            else window->m_semanticStatusDialog->findChild<QDialogButtonBox *>()
                ->button(QDialogButtonBox::Cancel)->click();
        } else if (action == QLatin1String("setup") || action == QLatin1String("download")) {
            QVERIFY(fixture.prepare(QStringLiteral("second")));
            if (action == QLatin1String("setup")) window->configureSemanticProvider();
            else window->downloadSemanticModel();
        } else if (action == QLatin1String("provider-path")) {
            QVERIFY(core.settings()->setSetting(QStringLiteral("analysis.semantic.providerPath"),
                                                QStringLiteral("/changed/provider")));
        } else if (action == QLatin1String("features-path")) {
            qApp->setProperty("muzaiten.dataDir", QDir(fixture.root).filePath(QStringLiteral("other-data")));
        } else if (action == QLatin1String("binary-path")) {
            QVERIFY(QFile::rename(fixture.binary, fixture.binary + QStringLiteral(".retired")));
        } else if (action == QLatin1String("close")) {
            window->close();
        } else {
            window.reset();
        }
        if (staleAccept != nullptr) staleAccept->click();
        QVERIFY(fixture.release());
        if (window != nullptr) {
            // Exercise an obsolete completion even when cancellation killed the helper first.
            window->finishSemanticStatusRequest(oldGeneration, true, semanticStatusFixture(), {});
            QTRY_VERIFY(window->m_semanticStatusGeneration != oldGeneration);
        }
        QTRY_VERIFY(oldProcess.isNull());
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        if (action == QLatin1String("setup") || action == QLatin1String("download")) {
            QTRY_VERIFY(QFileInfo::exists(fixture.startedPath(QStringLiteral("second"))));
            QVERIFY(core.hasSemanticProcess(window->m_semanticStatusGeneration));
            QVERIFY(fixture.release(QStringLiteral("second")));
            const QString expected = action == QLatin1String("setup") ? QStringLiteral("semantic.provider.setup")
                                                                     : QStringLiteral("semantic.model.consent");
            QTRY_VERIFY(window->m_semanticStatusDialog != nullptr
                        && window->m_semanticStatusDialog->objectName() == expected);
            window->cancelSemanticStatusRequest();
        } else if (window != nullptr) {
            QVERIFY(window->m_semanticStatusDialog == nullptr);
            QVERIFY(!core.hasSemanticProcess(window->m_semanticStatusGeneration));
        }
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QVERIFY(!QFileInfo::exists(fixture.downloadPath()));
        if (window != nullptr) {
            QVERIFY(core.processesEmpty());
        }
    }

private:
    QTemporaryDir m_stateRoot{navigationStateTemplate()};
};

QTEST_MAIN(SemanticStatusNavigationTest)
#include "test_semantic_status_navigation.moc"
