#include "TestJsonQt.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionActivationCheck.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionReleaseStore.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUuid>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <memory>
#include <optional>
#include <sys/utsname.h>
#include <unistd.h>

namespace {
using namespace Qt::StringLiterals;

QString machineArch()
{
    struct utsname uts {};
    if (::uname(&uts) == 0) return QString::fromLatin1(uts.machine);
    return u"x86_64"_s;
}

QByteArray sha256Hex(QByteArrayView data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

bool writeFile(const QString &path, const QByteArray &data, bool executable = false)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    if (f.write(data) != data.size()) return false;
    f.close();
    const auto perms = executable
        ? (QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)
        : (QFile::ReadOwner | QFile::WriteOwner);
    return QFile::setPermissions(path, perms);
}

QByteArray makeUstarArchive(const QList<QPair<QString, QByteArray>> &entries)
{
    QByteArray out;
    for (const auto &[name, body] : entries) {
        QByteArray header(512, '\0');
        const QByteArray nameBytes = name.toUtf8();
        Q_ASSERT(nameBytes.size() <= 100);
        std::memcpy(header.data(), nameBytes.constData(), static_cast<size_t>(nameBytes.size()));
        const QByteArray mode = "0000700";
        std::memcpy(header.data() + 100, mode.constData(), 7);
        const QByteArray zero7 = "0000000";
        std::memcpy(header.data() + 108, zero7.constData(), 7);
        std::memcpy(header.data() + 116, zero7.constData(), 7);
        const QByteArray sizeOct = QByteArray::number(body.size(), 8).rightJustified(11, '0');
        std::memcpy(header.data() + 124, sizeOct.constData(), 11);
        const QByteArray mtimeOct = "00000000000";
        std::memcpy(header.data() + 136, mtimeOct.constData(), 11);
        std::memset(header.data() + 148, ' ', 8);
        header[156] = '0';
        std::memcpy(header.data() + 257, "ustar", 6);
        header[263] = '0';
        header[264] = '0';

        unsigned int sum = 0;
        for (const char ch : header) sum += static_cast<unsigned char>(ch);
        const QByteArray cksum = QByteArray::number(sum, 8).rightJustified(6, '0');
        std::memcpy(header.data() + 148, cksum.constData(), 6);
        header[154] = '\0';
        header[155] = ' ';

        out.append(header);
        out.append(body);
        const qsizetype rem = body.size() % 512;
        if (rem != 0) out.append(QByteArray(512 - rem, '\0'));
    }
    out.append(QByteArray(1024, '\0'));
    return out;
}

struct ArchivePair {
    QString archivePath;
    QString metadataPath;
    QByteArray metadataDigest;
};

ArchivePair writeUnsignedRelease(const QString &dir, const QString &id, const QString &version,
                                 const QList<QPair<QString, QByteArray>> &files)
{
    const QByteArray tarData = makeUstarArchive(files);
    QJsonObject fileHashes;
    for (const auto &[name, body] : files)
        fileHashes.insert(name, QString::fromLatin1(sha256Hex(body)));
    const QJsonObject meta{
        {u"format"_s, u"muzaiten-release/1"_s},
        {u"id"_s, id},
        {u"version"_s, version},
        {u"trust"_s, u"unsigned"_s},
        {u"architecture"_s, machineArch()},
        {u"minimum_muzaiten"_s, u"1"_s},
        {u"published"_s, u"2026-01-01T00:00:00Z"_s},
        {u"sha256"_s, QString::fromLatin1(sha256Hex(tarData))},
        {u"files"_s, fileHashes},
    };
    const QByteArray metaBytes = QJsonDocument(meta).toJson(QJsonDocument::Compact);
    const QString stem = QDir(dir).filePath(id + u"-"_s + version + u".tar"_s);
    if (!writeFile(stem, tarData) || !writeFile(stem + u".json"_s, metaBytes))
        return {};
    return {stem, stem + u".json"_s, sha256Hex(metaBytes)};
}

class HostFixture {
public:
    QTemporaryDir temp;
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.manifestDirs = {temp.filePath(u"manifests"_s).toStdString()};
        paths.managedRoot = temp.filePath(u"managed"_s).toStdString();
        paths.dataRoot = temp.filePath(u"data"_s).toStdString();
        paths.stateRoot = temp.filePath(u"state"_s).toStdString();
        paths.cacheRoot = temp.filePath(u"cache"_s).toStdString();
        paths.outboxPath = temp.filePath(u"extensions.sqlite"_s).toStdString();
        QDir().mkpath(QString::fromStdString(paths.manifestDirs.front()));
        QDir().mkpath(QString::fromStdString(paths.managedRoot));
    }

    ~HostFixture()
    {
        close();
        closeSettings();
    }

    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(temp.filePath(u"settings.sqlite"_s).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        auto storageReady = [&] {
            return muzaiten::jsonqt::boolField(
                host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
        };
        if (storageReady()) return true;
        QEventLoop loop;
        bool ready = false;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto changedConn = host->extensionsChanged.connectScoped([&] {
            if (storageReady()) {
                ready = true;
                loop.quit();
            }
        });
        timeout.start(5000);
        loop.exec();
        return ready || storageReady();
    }

    bool close()
    {
        if (!host) return true;
        QEventLoop loop;
        bool closed = false;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        host->shutdown(std::chrono::milliseconds(2000), [&](bool) {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            timeout.start(5000);
            loop.exec();
        }
        host.reset();
        return closed;
    }

    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            QEventLoop flushLoop;
            std::optional<bool> flushed;
            QTimer flushTimeout;
            flushTimeout.setSingleShot(true);
            QObject::connect(&flushTimeout, &QTimer::timeout, &flushLoop, &QEventLoop::quit);
            mirror->flush({}, [&](bool result) {
                flushed = result;
                flushLoop.quit();
            });
            if (!flushed.has_value()) {
                flushTimeout.start(5000);
                flushLoop.exec();
            }
            ok = flushed.value_or(false);

            QEventLoop stopLoop;
            bool stopped = false;
            QTimer stopTimeout;
            stopTimeout.setSingleShot(true);
            QObject::connect(&stopTimeout, &QTimer::timeout, &stopLoop, &QEventLoop::quit);
            auto stopConn = mirror->stopped.connectScoped([&] {
                stopped = true;
                stopLoop.quit();
            });
            mirror->stop();
            if (!stopped) {
                stopTimeout.start(5000);
                stopLoop.exec();
            }
            ok = stopped && ok;
        }
        settings.reset();
        return ok;
    }

    QJsonObject installLocal(const QString &archivePath, QJsonObject extra = {})
    {
        extra.insert(u"archive"_s, archivePath);
        extra.insert(u"confirm_unsigned"_s, true);
        QEventLoop loop;
        std::optional<QJsonObject> reply;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        const auto extraJson = muzaiten::jsonqt::parseJsonObject(
            QJsonDocument(extra).toJson(QJsonDocument::Compact)).value_or(muzaiten::native::Json::object());
        host->releaseCommand("install", extraJson, [&](muzaiten::native::Json res) {
            reply = QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(res)).object();
            loop.quit();
        });
        if (!reply.has_value()) {
            timeout.start(5000);
            loop.exec();
        }
        if (!reply.has_value()) return {{u"ok"_s, false}, {u"error"_s, u"timeout"_s}};
        return *reply;
    }

    std::optional<ExtensionStatus> status(const QString &id) const
    {
        const std::string idStd = id.toStdString();
        for (const auto &ext : host->extensions())
            if (ext.id == idStd) return ext;
        return std::nullopt;
    }
};

QByteArray shellHelperScript()
{
    return QByteArrayLiteral(
        "#!/bin/sh\n"
        "if [ \"$1\" = \"self-check\" ]; then\n"
        "    marker=\"$2\"\n"
        "    mode_file=\"$3\"\n"
        "    printf 'ran\\n' >> \"$marker\"\n"
        "    mode=$(cat \"$mode_file\" 2>/dev/null || echo ok)\n"
        "    case \"$mode\" in\n"
        "        ok) printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\",\"player_revision\":\"rev01\"}\\n'; exit 0 ;;\n"
        "        fail) printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"player_js_unsupported\"}\\n'; exit 1 ;;\n"
        "        defer) printf '{\"v\":1,\"status\":\"deferred\",\"reason\":\"offline\"}\\n'; exit 75 ;;\n"
        "        timeout) sleep 10; exit 0 ;;\n"
        "    esac\n"
        "fi\n"
        "IFS= read -r _line || exit 1\n"
        "if [ \"$1\" = \"bad-hello\" ]; then\n"
        "    printf '{\"v\":1,\"type\":\"hello\",\"protocol_version\":1,\"extension\":{\"id\":\"example.solver\",\"version\":\"wrong\"},\"capabilities\":[]}\\n'\n"
        "    exit 0\n"
        "fi\n"
        "printf '{\"v\":1,\"type\":\"hello\",\"protocol_version\":1,\"extension\":{\"id\":\"example.solver\",\"version\":\"%s\"},\"capabilities\":[]}\\n' \"$1\"\n"
        "while IFS= read -r _msg; do :; done\n");
}
} // namespace

class ExtensionActivationCheckTest final : public QObject {
    Q_OBJECT
private slots:
    void manifestValidation();
    void runnerProtocolAndIsolation();
    void siblingTamperDetection();
    void hostLifecycleAndManualRollback();
};

void ExtensionActivationCheckTest::manifestValidation()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString bin = dir.filePath(u"helper"_s);
    QVERIFY(writeFile(bin, "#!/bin/sh\nexit 0\n", true));

    auto readWith = [&](const QJsonValue &activationCheckVal, bool includeFeature = true) {
        QJsonObject obj{
            {u"manifest_version"_s, 1},
            {u"id"_s, u"example.check"_s},
            {u"name"_s, u"Check Fixture"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, bin},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{}},
        };
        if (includeFeature)
            obj.insert(u"requires_features"_s, QJsonArray{u"activation-check"_s});
        if (!activationCheckVal.isUndefined())
            obj.insert(u"activation_check"_s, activationCheckVal);
        const QString path = dir.filePath(u"example.check.extension.json"_s);
        if (!writeFile(path, QJsonDocument(obj).toJson(QJsonDocument::Compact)))
            return ExtensionManifest{};
        return ExtensionManifestReader::read(path.toStdString());
    };

    // Omitted activation_check is valid with declared == false.
    {
        const auto m = readWith(QJsonValue::Undefined);
        QVERIFY(m.valid);
        QVERIFY(!m.activationCheck.declared);
        QVERIFY(std::ranges::find(m.negotiatedFeatures, std::string_view("activation-check")) != m.negotiatedFeatures.end());
    }

    // Valid defaults (timeout_ms defaults to 15000, requires_network to false).
    {
        const auto m = readWith(QJsonObject{
            {u"mode"_s, u"command"_s},
            {u"args"_s, QJsonArray{u"self-check"_s, u"--json"_s}},
        });
        QVERIFY(m.valid);
        QVERIFY(m.activationCheck.declared);
        QCOMPARE(m.activationCheck.arguments, (std::vector<std::string>{"self-check", "--json"}));
        QCOMPARE(m.activationCheck.timeoutMs, 15000);
        QCOMPARE(m.activationCheck.requiresNetwork, false);
    }

    // Valid explicit bounds.
    {
        const auto m = readWith(QJsonObject{
            {u"mode"_s, u"command"_s},
            {u"args"_s, QJsonArray{u"check"_s}},
            {u"timeout_ms"_s, 1000},
            {u"requires_network"_s, true},
        });
        QVERIFY(m.valid);
        QCOMPARE(m.activationCheck.timeoutMs, 1000);
        QCOMPARE(m.activationCheck.requiresNetwork, true);
    }
    {
        const auto m = readWith(QJsonObject{
            {u"mode"_s, u"command"_s},
            {u"args"_s, QJsonArray{u"check"_s}},
            {u"timeout_ms"_s, 20000},
        });
        QVERIFY(m.valid);
        QCOMPARE(m.activationCheck.timeoutMs, 20000);
    }

    // Invalid shapes and bounds.
    QVERIFY(!readWith(QJsonValue(true)).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"rpc"_s}, {u"args"_s, QJsonArray{u"a"_s}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"extra"_s, 1}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{}}}).valid);
    QJsonArray tooManyArgs;
    for (int i = 0; i < 17; ++i) tooManyArgs.append(u"x"_s);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, tooManyArgs}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u""_s}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{QString(257, QLatin1Char('a'))}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"bad\narg"_s}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"bad\rarg"_s}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{123}}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"timeout_ms"_s, 999}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"timeout_ms"_s, 20001}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"timeout_ms"_s, 1500.5}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"timeout_ms"_s, u"2000"_s}}).valid);
    QVERIFY(!readWith(QJsonObject{{u"mode"_s, u"command"_s}, {u"args"_s, QJsonArray{u"a"_s}}, {u"requires_network"_s, 1}}).valid);
}

void ExtensionActivationCheckTest::runnerProtocolAndIsolation()
{
    // Strict v1 JSON + exit-code agreement tests.
    {
        using ES = ExtensionActivationCheckRunner::ExitStatus;
        const auto ok = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":1,"status":"ok","reason":"ok","player_revision":"05692067"})");
        QCOMPARE(ok.outcome, ExtensionActivationCheckResult::Outcome::Passed);
        QCOMPARE(ok.playerRevision, std::string("05692067"));

        const auto badExit0 = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":1,"status":"failed","reason":"broken"})");
        QCOMPARE(badExit0.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(badExit0.rollbackReason, std::string("self_check_protocol_error"));

        const auto deferred = ExtensionActivationCheckRunner::parseOutput(
            75, ES::Normal, R"({"v":1,"status":"deferred","reason":"http_timeout"})");
        QCOMPARE(deferred.outcome, ExtensionActivationCheckResult::Outcome::Deferred);
        QCOMPARE(deferred.reason, std::string("http_timeout"));

        const auto badDeferredReason = ExtensionActivationCheckRunner::parseOutput(
            75, ES::Normal, R"({"v":1,"status":"deferred","reason":"synthetic_failed"})");
        QCOMPARE(badDeferredReason.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(badDeferredReason.rollbackReason, std::string("self_check_protocol_error"));

        const auto deferredWrongExit = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"deferred","reason":"offline"})");
        QCOMPARE(deferredWrongExit.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(deferredWrongExit.rollbackReason, std::string("self_check_protocol_error"));

        const auto failed = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"failed","reason":"player_js_unsupported"})");
        QCOMPARE(failed.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(failed.rollbackReason, std::string("self_check_player_js_unsupported"));

        const auto badVersion = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, R"({"v":2,"status":"ok","reason":"ok"})");
        QCOMPARE(badVersion.rollbackReason, std::string("self_check_protocol_error"));

        const auto badReasonChars = ExtensionActivationCheckRunner::parseOutput(
            1, ES::Normal, R"({"v":1,"status":"failed","reason":"bad/reason"})");
        QCOMPARE(badReasonChars.rollbackReason, std::string("self_check_protocol_error"));

        const auto invalidUtf8 = ExtensionActivationCheckRunner::parseOutput(
            0, ES::Normal, std::string("\xff\xfe", 2));
        QCOMPARE(invalidUtf8.rollbackReason, std::string("self_check_protocol_error"));

        const auto crashed = ExtensionActivationCheckRunner::parseOutput(
            11, ES::Crashed, {});
        QCOMPARE(crashed.outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(crashed.rollbackReason, std::string("self_check_crashed"));
    }

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString script = dir.filePath(u"probe.sh"_s);
    QVERIFY(writeFile(script, QByteArrayLiteral(
        "#!/bin/sh\n"
        "case \"$1\" in\n"
        "  env)\n"
        "    printf 'secret-stderr-noise\\n' >&2\n"
        "    if [ -n \"$MUZAITEN_TEST_SENTINEL\" ] || [ -n \"$DBUS_SESSION_BUS_ADDRESS\" ] || "
        "[ -n \"$WAYLAND_DISPLAY\" ] || [ -n \"$DISPLAY\" ] || [ -n \"$MUZAITEN_STATE_ROOT\" ] || "
        "[ -n \"$HTTP_PROXY\" ] || [ -n \"$HTTPS_PROXY\" ]; then\n"
        "      printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"env_leaked\"}\\n'; exit 1\n"
        "    fi\n"
        "    if [ \"$(pwd)\" != \"$MUZAITEN_EXTENSION_DATA_DIR\" ]; then\n"
        "      printf '{\"v\":1,\"status\":\"failed\",\"reason\":\"bad_cwd\"}\\n'; exit 1\n"
        "    fi\n"
        "    printf '%s' \"$HOME\" > \"$2\"\n"
        "    printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\"}\\n'; exit 0\n"
        "    ;;\n"
        "  crash)\n"
        "    kill -KILL $$\n"
        "    ;;\n"
        "  overflow)\n"
        "    printf '%70000s' ''\n"
        "    exit 0\n"
        "    ;;\n"
        "  hang)\n"
        "    sleep 30 &\n"
        "    echo $! > \"$2\"\n"
        "    wait\n"
        "    ;;\n"
        "  stray_child)\n"
        "    sleep 30 >/dev/null 2>&1 </dev/null &\n"
        "    echo $! > \"$2\"\n"
        "    printf '{\"v\":1,\"status\":\"ok\",\"reason\":\"ok\"}\\n'\n"
        "    exit 0\n"
        "    ;;\n"
        "esac\n"), true));

    auto runCheck = [&](const QStringList &args, int timeoutOverrideMs = 0) -> std::optional<ExtensionActivationCheckResult> {
        ExtensionActivationCheckRunner runner;
        ExtensionActivationCheck spec{true, muzaiten::jsonqt::stdListFromQStrList(args), 15000, false};
        QEventLoop loop;
        std::optional<ExtensionActivationCheckResult> out;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        runner.start(script.toStdString(), spec, timeoutOverrideMs, [&](ExtensionActivationCheckResult r) {
            out = std::move(r);
            loop.quit();
        });
        if (!out.has_value()) {
            timeout.start(5000);
            loop.exec();
        }
        return out;
    };

    // Isolation, scrubbed env, cwd, and temp dir cleanup.
    {
        qputenv("MUZAITEN_TEST_SENTINEL", "must-not-leak");
        qputenv("HTTP_PROXY", "http://127.0.0.1:9");
        const QString homeRecord = dir.filePath(u"home-path.txt"_s);
        const auto res = runCheck({u"env"_s, homeRecord});
        qunsetenv("MUZAITEN_TEST_SENTINEL");
        qunsetenv("HTTP_PROXY");
        QVERIFY(res.has_value());
        QCOMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Passed);
        QFile f(homeRecord);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString childHome = QString::fromUtf8(f.readAll());
        QVERIFY(!childHome.isEmpty());
        QVERIFY(!QFileInfo::exists(childHome));
    }

    // Crash via signal.
    {
        const auto res = runCheck({u"crash"_s});
        QVERIFY(res.has_value());
        QCOMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(res->rollbackReason, u"self_check_crashed"_s);
    }

    // >64 KiB stdout cap kills process and returns protocol_error.
    {
        const auto res = runCheck({u"overflow"_s});
        QVERIFY(res.has_value());
        QCOMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(res->rollbackReason, u"self_check_protocol_error"_s);
    }

    // Timeout kills entire process group including background grandchild.
    {
        const QString pidFile = dir.filePath(u"child.pid"_s);
        const auto res = runCheck({u"hang"_s, pidFile}, 100);
        QVERIFY(res.has_value());
        QCOMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Failed);
        QCOMPARE(res->rollbackReason, u"self_check_timeout"_s);
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        bool ok = false;
        const pid_t grandchild = static_cast<pid_t>(QString::fromUtf8(f.readAll()).trimmed().toLongLong(&ok));
        QVERIFY(ok && grandchild > 0);
        bool dead = false;
        for (int attempt = 0; attempt < 250; ++attempt) {
            if (::kill(grandchild, 0) != 0 && errno == ESRCH) {
                dead = true;
                break;
            }
            ::usleep(2000);
        }
        QVERIFY(dead);
    }

    // Normal exit also kills the child process group so stray background grandchildren cannot linger.
    {
        const QString pidFile = dir.filePath(u"stray-child.pid"_s);
        const auto res = runCheck({u"stray_child"_s, pidFile});
        QVERIFY(res.has_value());
        QCOMPARE(res->outcome, ExtensionActivationCheckResult::Outcome::Passed);
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        bool ok = false;
        const pid_t grandchild = static_cast<pid_t>(QString::fromUtf8(f.readAll()).trimmed().toLongLong(&ok));
        QVERIFY(ok && grandchild > 0);
        bool dead = false;
        for (int attempt = 0; attempt < 250; ++attempt) {
            if (::kill(grandchild, 0) != 0 && errno == ESRCH) {
                dead = true;
                break;
            }
            ::usleep(2000);
        }
        QVERIFY(dead);
    }
}

void ExtensionActivationCheckTest::siblingTamperDetection()
{
    HostFixture fx;
    const QString ext = u"example.tamper"_s;
    const std::string extStd = ext.toStdString();
    const QString versionDirName = u"1-0123456789abcdef0123456789abcdef"_s;
    const QString versionDir = QDir(QString::fromStdString(fx.paths.managedRoot)).filePath(ext + u"/"_s + versionDirName);

    const QByteArray helperBytes = shellHelperScript();
    const QByteArray siblingBytes = "export const solver = 1;\n";
    const QByteArray manifestBytes = QJsonDocument(QJsonObject{
        {u"manifest_version"_s, 1},
        {u"id"_s, ext},
        {u"name"_s, u"Tamper Fixture"_s},
        {u"version"_s, u"1"_s},
        {u"executable"_s, u"helper"_s},
        {u"args"_s, QJsonArray{u"1"_s}},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"capabilities"_s, QJsonArray{}},
    }).toJson(QJsonDocument::Compact);

    QVERIFY(writeFile(QDir(versionDir).filePath(ext + u".extension.json"_s), manifestBytes));
    QVERIFY(writeFile(QDir(versionDir).filePath(u"helper"_s), helperBytes, true));
    QVERIFY(writeFile(QDir(versionDir).filePath(u"solver.js"_s), siblingBytes));

    const QByteArray metaBytes = QJsonDocument(QJsonObject{
        {u"format"_s, u"muzaiten-release/1"_s},
        {u"id"_s, ext},
        {u"version"_s, u"1"_s},
        {u"trust"_s, u"unsigned"_s},
        {u"architecture"_s, machineArch()},
        {u"minimum_muzaiten"_s, u"1"_s},
        {u"published"_s, u"2026-01-01T00:00:00Z"_s},
        {u"sha256"_s, QString(64, QLatin1Char('0'))},
        {u"files"_s, QJsonObject{
            {ext + u".extension.json"_s, QString::fromLatin1(sha256Hex(manifestBytes))},
            {u"helper"_s, QString::fromLatin1(sha256Hex(helperBytes))},
            {u"solver.js"_s, QString::fromLatin1(sha256Hex(siblingBytes))},
        }},
    }).toJson(QJsonDocument::Compact);
    QVERIFY(writeFile(QDir(versionDir).filePath(u".release/metadata.json"_s), metaBytes));

    const auto manifest = ExtensionManifestReader::read(QDir(versionDir).filePath(ext + u".extension.json"_s).toStdString());
    QVERIFY(manifest.valid);

    const QJsonObject record{
        {u"version"_s, u"1"_s},
        {u"directory"_s, versionDirName},
        {u"installed_digest"_s, QString::fromLatin1(sha256Hex(metaBytes))},
        {u"approved_files"_s, QString::fromStdString(manifest.fingerprint)},
        {u"highest"_s, u"1"_s},
        {u"highest_digest"_s, QString::fromLatin1(sha256Hex(metaBytes))},
        {u"trust"_s, u"unsigned"_s},
    };
    QVERIFY(writeFile(QDir(QString::fromStdString(fx.paths.managedRoot)).filePath(ext + u"/active.json"_s),
                      QJsonDocument(record).toJson(QJsonDocument::Compact)));

    const auto recordJson = muzaiten::jsonqt::parseJsonObject(
        QJsonDocument(record).toJson(QJsonDocument::Compact)).value_or(muzaiten::native::Json::object());
    ExtensionReleaseStore store(fx.paths.managedRoot);
    QVERIFY(store.verifyManagedFiles(extStd, recordJson));

    // Modify sibling file bytes -> verifyManagedFiles rejects and ExtensionHost refuses enable.
    const QString siblingPath = QDir(versionDir).filePath(u"solver.js"_s);
    QVERIFY(writeFile(siblingPath, "export const solver = 999;\n"));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));

    QVERIFY(fx.start());
    QVERIFY(!fx.host->setEnabled(extStd, true));
    QVERIFY(fx.host->lastError().contains("Managed files changed"));

    // Replace sibling with symlink to identical bytes -> O_NOFOLLOW still rejects.
    const QString externalCopy = fx.temp.filePath(u"outside.js"_s);
    QVERIFY(writeFile(externalCopy, siblingBytes));
    QVERIFY(QFile::remove(siblingPath));
    QVERIFY(QFile::link(externalCopy, siblingPath));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));

    // Restore regular file, tamper with .release/metadata.json -> installed_digest rejects.
    QVERIFY(QFile::remove(siblingPath));
    QVERIFY(writeFile(siblingPath, siblingBytes));
    QVERIFY(store.verifyManagedFiles(extStd, recordJson));

    // Unlisted extra file in version directory is rejected.
    const QString extraFile = QDir(versionDir).filePath(u"sitecustomize.py"_s);
    QVERIFY(writeFile(extraFile, "print('shadow')\n"));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));
    QVERIFY(QFile::remove(extraFile));
    QVERIFY(store.verifyManagedFiles(extStd, recordJson));

    // Unlisted extra file in .release directory is rejected.
    const QString extraReceipt = QDir(versionDir).filePath(u".release/extra.txt"_s);
    QVERIFY(writeFile(extraReceipt, "unexpected\n"));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));
    QVERIFY(QFile::remove(extraReceipt));
    QVERIFY(store.verifyManagedFiles(extStd, recordJson));

    // Unlisted extra subdirectory in version directory is rejected.
    const QString extraDir = QDir(versionDir).filePath(u"extra_dir"_s);
    QVERIFY(QDir().mkpath(extraDir));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));
    QVERIFY(QDir().rmdir(extraDir));
    QVERIFY(store.verifyManagedFiles(extStd, recordJson));

    QVERIFY(writeFile(QDir(versionDir).filePath(u".release/metadata.json"_s), metaBytes + " "));
    QVERIFY(!store.verifyManagedFiles(extStd, recordJson));
}

void ExtensionActivationCheckTest::hostLifecycleAndManualRollback()
{
    HostFixture fx;
    fx.timing.launchProbationMs = 800;
    QVERIFY(fx.start());

    const QString ext = u"example.solver"_s;
    const QString archiveDir = fx.temp.filePath(u"archives"_s);
    const QString markerPath = fx.temp.filePath(u"self-check.marker"_s);
    const QString modePath = fx.temp.filePath(u"self-check.mode"_s);
    QVERIFY(writeFile(modePath, "ok"));

    auto buildRelease = [&](const QString &version, const QString &helloArg) {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, ext},
            {u"name"_s, u"Solver Fixture"_s},
            {u"version"_s, version},
            {u"executable"_s, u"helper"_s},
            {u"args"_s, QJsonArray{helloArg}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"optional_features"_s, QJsonArray{u"activation-check"_s}},
            {u"activation_check"_s, QJsonObject{
                {u"mode"_s, u"command"_s},
                {u"args"_s, QJsonArray{u"self-check"_s, markerPath, modePath}},
                {u"timeout_ms"_s, 5000},
                {u"requires_network"_s, true},
            }},
            {u"capabilities"_s, QJsonArray{}},
        };
        return writeUnsignedRelease(archiveDir, ext, version, {
            {ext + u".extension.json"_s, QJsonDocument(manifest).toJson(QJsonDocument::Compact)},
            {u"helper"_s, shellHelperScript()},
            {u"solver.js"_s, "const v = " + version.toUtf8() + ";\n"},
        });
    };

    auto activeJson = [&] {
        QFile f(QDir(QString::fromStdString(fx.paths.managedRoot)).filePath(ext + u"/active.json"_s));
        if (!f.open(QIODevice::ReadOnly)) return QJsonObject{};
        return QJsonDocument::fromJson(f.readAll()).object();
    };

    // 1. Fresh unapproved install NEVER executes the candidate binary.
    const auto v1 = buildRelease(u"1"_s, u"1"_s);
    const auto r1 = fx.installLocal(v1.archivePath);
    QVERIFY2(r1.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(r1).toJson(QJsonDocument::Compact)));
    QVERIFY(!QFileInfo::exists(markerPath));
    QCOMPARE(activeJson().value(u"version"_s).toString(), u"1"_s);
    const auto st1 = fx.status(ext);
    QVERIFY(st1.has_value());
    QCOMPARE(st1->state, ExtensionStatus::State::Disabled);

    // Enable v1 so subsequent upgrades trigger Stage 1 + Stage 2.
    QVERIFY2(fx.host->setEnabled(ext.toStdString(), true), fx.host->lastError().c_str());
    QCOMPARE(activeJson().value(u"version"_s).toString(), u"1"_s);

    // 2. Stage 1 fail keeps LKG v1, sets failed_version & rollback_reason, cleans up staged dir.
    QVERIFY(writeFile(modePath, "fail"));
    const auto v2 = buildRelease(u"2"_s, u"2"_s);
    const auto r2 = fx.installLocal(v2.archivePath);
    QVERIFY(!r2.value(u"ok"_s).toBool());
    QVERIFY(r2.value(u"error"_s).toString().contains(u"self_check_player_js_unsupported"_s));
    QVERIFY(QFileInfo::exists(markerPath));
    const auto a2 = activeJson();
    QCOMPARE(a2.value(u"version"_s).toString(), u"1"_s);
    QCOMPARE(a2.value(u"failed_version"_s).toString(), u"2"_s);
    QCOMPARE(a2.value(u"rollback_reason"_s).toString(), u"self_check_player_js_unsupported"_s);
    const QStringList dirsAfterV2 = QDir(QDir(QString::fromStdString(fx.paths.managedRoot)).filePath(ext))
        .entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    QCOMPARE(dirsAfterV2.size(), 1);
    QCOMPARE(dirsAfterV2.first(), a2.value(u"directory"_s).toString());

    // 3. Stage 1 deferred keeps LKG v1 without blacklisting v3, then retries cleanly once online.
    QVERIFY(writeFile(modePath, "defer"));
    const auto v3 = buildRelease(u"3"_s, u"3"_s);
    const auto r3Defer = fx.installLocal(v3.archivePath);
    QVERIFY(!r3Defer.value(u"ok"_s).toBool());
    QVERIFY(r3Defer.value(u"error"_s).toString().contains(u"deferred"_s));
    const auto a3Defer = activeJson();
    QCOMPARE(a3Defer.value(u"version"_s).toString(), u"1"_s);
    QCOMPARE(a3Defer.value(u"failed_version"_s).toString(), u"2"_s);
    QVERIFY(a3Defer.value(u"auto_reason"_s).toString().startsWith(u"Deferred:"_s));

    QVERIFY(writeFile(modePath, "ok"));
    const auto r3Ok = fx.installLocal(v3.archivePath);
    QVERIFY2(r3Ok.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(r3Ok).toJson(QJsonDocument::Compact)));
    const auto a3Ok = activeJson();
    QCOMPARE(a3Ok.value(u"version"_s).toString(), u"3"_s);
    QVERIFY(!a3Ok.contains(u"probation"_s));
    QCOMPARE(fx.status(ext)->version, u"3"_s);

    // 4. Stage 2 manual-upgrade rollback: passes Stage 1, fails hello handshake -> restores v3.
    QVERIFY(writeFile(modePath, "ok"));
    const auto v4 = buildRelease(u"4"_s, u"bad-hello"_s);
    const auto r4 = fx.installLocal(v4.archivePath);
    QVERIFY(!r4.value(u"ok"_s).toBool());
    QVERIFY(r4.value(u"error"_s).toString().contains(u"handshake_failed"_s));
    const auto a4 = activeJson();
    QCOMPARE(a4.value(u"version"_s).toString(), u"3"_s);
    QVERIFY(!a4.contains(u"probation"_s));
    QCOMPARE(a4.value(u"failed_version"_s).toString(), u"4"_s);
    QCOMPARE(a4.value(u"rollback_reason"_s).toString(), u"handshake_failed"_s);
    const auto st4 = fx.status(ext);
    QVERIFY(st4.has_value());
    QCOMPARE(st4->version, u"3"_s);
    QCOMPARE(st4->approvedVersion, u"3"_s);
}

QTEST_MAIN(ExtensionActivationCheckTest)
#include "test_extension_activation_check.moc"
