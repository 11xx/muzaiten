#include "app/StoreGeneration.h"
#include "authority/AuthorityClient.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include "NativeTestSockets.h"
#include "RuntimeFixture.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <QUrlQuery>
#include <QtTest>

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <atomic>
#include <sqlite3.h>
#include <sys/stat.h>

using namespace Qt::StringLiterals;
namespace authority = muzaiten::authority;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;

namespace {

constexpr auto kUuidSame = "11111111-2222-4333-8444-555555555555";
constexpr auto kUuidRedirectOld = "22222222-3333-4444-8555-666666666666";
constexpr auto kUuidRedirectNew = "33333333-4444-4555-8666-777777777777";
constexpr auto kUuidRateLimited = "44444444-5555-4666-8777-888888888888";
constexpr auto kUuidNotFound = "55555555-6666-4777-8888-999999999999";
constexpr auto kUuidUnavailable = "66666666-7777-4888-8999-aaaaaaaaaaaa";
constexpr auto kAcoustIdTrack = "77777777-8888-4999-8aaa-bbbbbbbbbbbb";

// Loopback HTTP server running on its own thread so synchronous CLI or client calls
// never deadlock waiting for the test main thread.
class MockAuthorityServer final {
public:
    MockAuthorityServer()
    {
        m_worker = new QObject();
        m_worker->moveToThread(&m_thread);
        m_thread.start();
        QMetaObject::invokeMethod(
            m_worker,
            [this] {
                m_server = new muzaiten::test::NativeTestTcpServer(m_worker);
                m_server->onNewConnection([this] {
                    while (auto *socket = m_server->nextPendingConnection()) {
                        auto buffer = std::make_shared<QByteArray>();
                        socket->onReadyRead([this, socket, buffer] {
                            buffer->append(socket->readAll());
                            const qsizetype headerEnd = buffer->indexOf("\r\n\r\n");
                            if (headerEnd < 0) return;
                            const QByteArray headerBlock = buffer->left(headerEnd);
                            qsizetype contentLength = 0;
                            for (const QByteArray &line : headerBlock.split('\n')) {
                                if (line.toLower().startsWith("content-length:")) {
                                    contentLength = line.mid(15).trimmed().toLongLong();
                                }
                            }
                            if (buffer->size() < headerEnd + 4 + contentLength) return;
                            const QByteArray body = buffer->mid(headerEnd + 4, contentLength);
                            handleRequest(socket, headerBlock, body);
                            socket->disconnectFromHost();
                            socket->deleteLater();
                        });
                    }
                });
                m_server->listen(0);
                m_port.store(m_server->serverPort());
            },
            Qt::BlockingQueuedConnection);
    }

    ~MockAuthorityServer()
    {
        QMetaObject::invokeMethod(
            m_worker,
            [this] {
                if (m_server) {
                    m_server->close();
                    delete m_server;
                    m_server = nullptr;
                }
                delete m_worker;
                m_worker = nullptr;
            },
            Qt::BlockingQueuedConnection);
        m_thread.quit();
        m_thread.wait();
    }

    quint16 port() const { return m_port.load(); }
    QString musicBrainzBaseUrl() const { return QStringLiteral("http://127.0.0.1:%1/ws/2").arg(port()); }
    QString acoustIdUrl() const { return QStringLiteral("http://127.0.0.1:%1/v2/lookup").arg(port()); }
    int rateLimitHits() const { return m_rateLimitHits.load(); }
    int etagNotModifiedHits() const { return m_etagHits.load(); }

private:
    void writeResponse(muzaiten::test::NativeTestSocket *socket, int status, const QByteArray &reason,
        const QByteArray &body, const QList<QPair<QByteArray, QByteArray>> &extraHeaders = {})
    {
        QByteArray out = "HTTP/1.1 " + QByteArray::number(status) + " " + reason + "\r\n";
        out += "Content-Type: application/json\r\n";
        out += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        out += "Connection: close\r\n";
        for (const auto &[k, v] : extraHeaders) {
            out += k + ": " + v + "\r\n";
        }
        out += "\r\n";
        out += body;
        socket->write(out);
        socket->flush();
    }

    void handleRequest(muzaiten::test::NativeTestSocket *socket, const QByteArray &headerBlock, const QByteArray &body)
    {
        const QList<QByteArray> lines = headerBlock.split('\n');
        if (lines.isEmpty()) {
            writeResponse(socket, 400, "Bad Request", R"({"error":"bad request"})");
            return;
        }
        const QList<QByteArray> parts = lines.first().trimmed().split(' ');
        if (parts.size() < 2) {
            writeResponse(socket, 400, "Bad Request", R"({"error":"bad request"})");
            return;
        }
        const QByteArray method = parts[0];
        const QByteArray target = parts[1];
        QByteArray ifNoneMatch;
        for (qsizetype i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines[i].trimmed();
            if (line.toLower().startsWith("if-none-match:")) {
                ifNoneMatch = line.mid(14).trimmed();
            }
        }

        if (method == "POST" && target.startsWith("/v2/lookup")) {
            const QUrlQuery form(QString::fromUtf8(body));
            if (form.queryItemValue(u"client"_s) != u"test-key"_s
                || form.queryItemValue(u"fingerprint"_s).isEmpty()) {
                writeResponse(socket, 200, "OK",
                    R"({"status":"error","error":{"code":4,"message":"invalid API key"}})");
                return;
            }
            const QByteArray resp = QByteArray(R"({"status":"ok","results":[{"id":")")
                + kAcoustIdTrack
                + R"(","score":0.97,"recordings":[{"id":")"
                + kUuidSame
                + R"("}]}]})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }

        const qsizetype qPos = target.indexOf('?');
        const QByteArray path = qPos >= 0 ? target.left(qPos) : target;
        if (method == "GET" && path == QByteArray("/ws/2/recording/") + kUuidSame) {
            if (ifNoneMatch == "\"mb-same-v1\"") {
                ++m_etagHits;
                writeResponse(socket, 304, "Not Modified", {}, {{"ETag", "\"mb-same-v1\""}});
                return;
            }
            const QByteArray resp = QByteArray(R"({"id":")") + kUuidSame
                + R"(","title":"Authority Canonical Song","length":12000,"isrcs":["USRC17607839"]})";
            writeResponse(socket, 200, "OK", resp, {{"ETag", "\"mb-same-v1\""}});
            return;
        }
        if (method == "GET" && path == QByteArray("/ws/2/recording/") + kUuidRedirectOld) {
            const QByteArray resp = QByteArray(R"({"id":")") + kUuidRedirectNew
                + R"(","title":"Merged Canonical Recording","length":12000,"isrcs":["GBAYE0601498"]})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }
        if (method == "GET" && path == QByteArray("/ws/2/recording/") + kUuidRateLimited) {
            const int hit = ++m_rateLimitHits;
            if (hit == 1) {
                writeResponse(socket, 429, "Too Many Requests", R"({"error":"slow down"})", {{"Retry-After", "0"}});
                return;
            }
            const QByteArray resp = QByteArray(R"({"id":")") + kUuidRateLimited
                + R"(","title":"Recovered After 429","length":12000})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }
        if (method == "GET" && path == QByteArray("/ws/2/recording/") + kUuidNotFound) {
            writeResponse(socket, 404, "Not Found", R"({"error":"Not Found"})");
            return;
        }
        if (method == "GET" && path == QByteArray("/ws/2/recording/") + kUuidUnavailable) {
            writeResponse(socket, 503, "Service Unavailable", R"({"error":"Service Unavailable"})",
                {{"Retry-After", "0"}});
            return;
        }
        writeResponse(socket, 404, "Not Found", R"({"error":"unknown path"})");
    }

    QThread m_thread;
    QObject *m_worker = nullptr;
    muzaiten::test::NativeTestTcpServer *m_server = nullptr;
    std::atomic<quint16> m_port{0};
    std::atomic<int> m_rateLimitHits{0};
    std::atomic<int> m_etagHits{0};
};

QString melodyExpr()
{
    return u"aevalsrc='0.3*(between(t,0,3)*sin(2*PI*261.63*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*220.00*t)+between(t,9,12)*sin(2*PI*196.00*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*329.63*t)+between(t,3,6)*sin(2*PI*369.99*t)+between(t,6,9)*sin(2*PI*261.63*t)+between(t,9,12)*sin(2*PI*246.94*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*440.00*t)+between(t,6,9)*sin(2*PI*329.63*t)+between(t,9,12)*sin(2*PI*293.66*t))':s=48000:d=12"_s;
}

bool renderAudio(const QString &path, const QStringList &codecArgs,
    const QString &title, const QString &artist, const QString &album, const QString &mbid = {})
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    QStringList args{u"-y"_s, u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s, melodyExpr(),
        u"-ac"_s, u"2"_s, u"-threads"_s, u"1"_s};
    args << codecArgs << path;
    QProcess ffmpeg;
    ffmpeg.start(u"ffmpeg"_s, args);
    if (!ffmpeg.waitForFinished(30000) || ffmpeg.exitCode() != 0) {
        qWarning() << "ffmpeg failed:" << ffmpeg.readAllStandardError();
        return false;
    }
    const auto native = QFile::encodeName(path);
    TagLib::FileRef ref(native.constData(), false);
    if (ref.isNull() || !ref.file()) return false;
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(title.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(artist.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(album.toUtf8().constData(), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!mbid.isEmpty()) {
        props.insert("MUSICBRAINZ_TRACKID", TagLib::String(mbid.toUtf8().constData(), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    QDir().mkpath(QString::fromStdString(profile.data));
    QDir().mkpath(QString::fromStdString(profile.state));
    QDir().mkpath(QString::fromStdString(profile.cache));
    QDir().mkpath(QString::fromStdString(profile.config));
    ::chmod(profile.data.c_str(), 0700);
    ::chmod(profile.state.c_str(), 0700);
    ::chmod(profile.cache.c_str(), 0700);
    ::chmod(profile.config.c_str(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!QTest::qWaitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return QTest::qWaitFor([&] { return stopped; }, 10000);
}

QString coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return QString::fromStdString(profile.data) + u"/generations/"_s + QString::fromStdString(generation.text()) + u"/core.sqlite"_s;
}

ScanRoot makeScanRoot(const QString &path)
{
    ScanRoot root;
    root.path = path.toStdString();
    root.name = QFileInfo(path).fileName().toStdString();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(RuntimeFixture &fixture, const QString &root)
{
    bool finished = false;
    bool succeeded = false;
    auto conn = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) return;
        finished = true;
        succeeded = outcome.error.empty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root.toStdString());
    if (!QTest::qWaitFor([&] { return finished; }, 20000) || !succeeded) return false;
    return QTest::qWaitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) return std::unexpected(req.error());
    if (!QTest::qWaitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out"});
    }
    return std::move(*out);
}

QString sqlText(const QString &dbPath, const char *sql, const QString &arg = {})
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(QFile::encodeName(dbPath).constData(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return {};
    }
    const QScopeGuard closeDb([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    const QScopeGuard fin([&] { sqlite3_finalize(stmt); });
    const QByteArray utf8 = arg.toUtf8();
    if (!arg.isEmpty()) sqlite3_bind_text(stmt, 1, utf8.constData(), utf8.size(), SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) return {};
    return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)), sqlite3_column_bytes(stmt, 0));
}

int runTool(const QString &binary, const QStringList &args, QByteArray &stdOut, QByteArray &stdErr)
{
    QProcess proc;
    proc.start(binary, args);
    if (!proc.waitForFinished(60000)) {
        proc.kill();
        proc.waitForFinished(5000);
        return -1;
    }
    stdOut = proc.readAllStandardOutput();
    stdErr = proc.readAllStandardError();
    return proc.exitCode();
}

} // namespace

class CoreAuthorityResolverTest final : public QObject {
    Q_OBJECT

private slots:
    void musicBrainzFourOutcomesRetryAndEtagCache();
    void picardTaggedMultiCodecUnifiesUnderAuthorityUuidV8AndMahafInterop();
    void optInAcoustIdLookupEmitsCandidateLinksOnly();
};

void CoreAuthorityResolverTest::musicBrainzFourOutcomesRetryAndEtagCache()
{
    MockAuthorityServer server;
    QVERIFY(server.port() > 0);

    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY required");

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([prevRoot, prevGen] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
    });

    QTemporaryDir state;
    QVERIFY(state.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);

    const QString cacheDir = state.filePath(u"mb-cache"_s);
    QByteArray out, err;

    // 1. same (200 OK with ETag)
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidSame),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    QJsonObject resJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(resJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(resJson.value(u"same"_s).toInt(), 1);
    QCOMPARE(resJson.value(u"from_cache"_s).toInt(), 0);
    const QJsonObject firstItem = resJson.value(u"results"_s).toArray().first().toObject();
    const QString expectedAuthEntity = QString::fromStdString(
        md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidSame).format());
    QCOMPARE(firstItem.value(u"requested_entity"_s).toString(), expectedAuthEntity);
    QVERIFY(!firstItem.value(u"metadata_evidence"_s).toString().isEmpty());

    // 2. second call hits 304 Not Modified via ETag cache.
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidSame),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    resJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(resJson.value(u"same"_s).toInt(), 1);
    QCOMPARE(resJson.value(u"from_cache"_s).toInt(), 1);
    QCOMPARE(server.etagNotModifiedHits(), 1);

    // 3. redirect (old MBID -> merged new MBID with retractable same-as link)
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidRedirectOld),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    resJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(resJson.value(u"redirect"_s).toInt(), 1);
    const QJsonObject redirItem = resJson.value(u"results"_s).toArray().first().toObject();
    QVERIFY(!redirItem.value(u"redirect_link"_s).toString().isEmpty());
    const std::string oldEntity = md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidRedirectOld).format();
    const std::string newEntity = md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidRedirectNew).format();
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto gOld = store->canonical(domain::AliasRelation::SameAs, oldEntity);
        const auto gNew = store->canonical(domain::AliasRelation::SameAs, newEntity);
        QVERIFY(gOld && gNew);
        QCOMPARE(gOld->canonical, gNew->canonical);
        QCOMPARE(gOld->members.size(), std::size_t(2));
    }

    // 4. 429 Too Many Requests with Retry-After -> automatic backoff & recovery
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidRateLimited),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    resJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(resJson.value(u"same"_s).toInt(), 1);
    QCOMPARE(server.rateLimitHits(), 2);
    QCOMPARE(resJson.value(u"results"_s).toArray().first().toObject().value(u"retries"_s).toInt(), 1);

    // 5. 404 -> not-found (no resolved, no identified-by link)
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidNotFound),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    resJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(resJson.value(u"not_found"_s).toInt(), 1);
    QVERIFY(resJson.value(u"results"_s).toArray().first().toObject().value(u"link"_s).toString().isEmpty());

    // 6. 503 -> unavailable after retries
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s,
        u"--mbid"_s, QString::fromLatin1(kUuidUnavailable),
        u"--base-url"_s, server.musicBrainzBaseUrl(),
        u"--cache-dir"_s, cacheDir, u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    resJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(resJson.value(u"unavailable"_s).toInt(), 1);

    // Verify authority status counts all four outcomes accurately.
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"status"_s}, out, err), 0);
    const QJsonObject statusJson = QJsonDocument::fromJson(out).object();
    QVERIFY(statusJson.value(u"ok"_s).toBool());
    QVERIFY(statusJson.value(u"resolved_same"_s).toInt() >= 3); // kUuidSame, kUuidRedirectNew, kUuidRateLimited
    QCOMPARE(statusJson.value(u"resolved_redirect"_s).toInt(), 1);
    QCOMPARE(statusJson.value(u"resolved_not_found"_s).toInt(), 1);
    QCOMPARE(statusJson.value(u"resolved_unavailable"_s).toInt(), 1);
}

void CoreAuthorityResolverTest::picardTaggedMultiCodecUnifiesUnderAuthorityUuidV8AndMahafInterop()
{
    MockAuthorityServer server;
    QVERIFY(server.port() > 0);

    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    const QString conformBin = QString::fromLocal8Bit(qgetenv("MDM_CONFORM_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY required");
    QVERIFY2(!conformBin.isEmpty() && QFileInfo::exists(conformBin), "MDM_CONFORM_BINARY required");

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const QScopeGuard restore([prevRoot, prevGen] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
    });

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString flacPath = root + u"/AlbumA/canonical.flac"_s;
    const QString mp3Path = root + u"/AlbumB/canonical.mp3"_s;
    QVERIFY(renderAudio(flacPath, {u"-c:a"_s, u"flac"_s},
        u"Authority Canonical Song"_s, u"Authority Artist"_s, u"FLAC Pressing"_s, QString::fromLatin1(kUuidSame)));
    QVERIFY(renderAudio(mp3Path, {u"-c:a"_s, u"libmp3lame"_s, u"-b:a"_s, u"192k"_s},
        u"Authority Canonical Song"_s, u"Authority Artist"_s, u"MP3 Pressing"_s, QString::fromLatin1(kUuidSame)));

    QString recFlac, recMp3;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        QVERIFY(awaitScan(fixture, root));

        recFlac = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"AlbumA/canonical.flac"_s);
        recMp3 = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"AlbumB/canonical.mp3"_s);
        QVERIFY(!recFlac.isEmpty() && !recMp3.isEmpty() && recFlac != recMp3);
        QVERIFY(fixture.shutdown());
    }

    QByteArray out, err;
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"status"_s}, out, err), 0);
    QCOMPARE(QJsonDocument::fromJson(out).object().value(u"pending_recording_mbids"_s).toInt(), 1);

    // Resolve pending MBIDs and apply bindings so recording-mbid-bucket/1 unifies both local files
    // directly under deterministic UUIDv8 TypeId::forAuthorityRecord("musicbrainz-recording:" + kUuidSame).
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"resolve"_s, u"--pending"_s,
        u"--base-url"_s, server.musicBrainzBaseUrl(), u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    const QJsonObject resJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(resJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(resJson.value(u"same"_s).toInt(), 1);
    QVERIFY2(resJson.value(u"binding_additions"_s).toInt() >= 2, out.constData());

    const std::string authorityEntity = md::TypeId::forAuthorityRecord(
        std::string("musicbrainz-recording:") + kUuidSame).format();
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recFlac.toStdString());
        const auto groupB = store->canonical(domain::AliasRelation::SameAs, recMp3.toStdString());
        const auto groupAuth = store->canonical(domain::AliasRelation::SameAs, authorityEntity);
        QVERIFY(groupA && groupB && groupAuth);
        QCOMPARE(groupA->canonical, groupB->canonical);
        QCOMPARE(groupA->canonical, groupAuth->canonical);
        QCOMPARE(groupA->members.size(), std::size_t(3)); // recFlac + recMp3 + authorityEntity

        // Both files remain distinct playable sources under the unified recording.
        const auto sources = store->recordingSources(authorityEntity);
        QVERIFY(sources && sources->size() == 2);

        // Catalogue metadata (title + ISRC) was admitted on the authority recording.
        const auto catEv = store->evidenceFor(authorityEntity, "catalogue-metadata/1", 10);
        QVERIFY(catEv && !catEv->empty());
    }

    // Create a playlist referencing the authority UUIDv8 recording and rate one copy -> propagates to all 3.
    QString playlistId;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const auto install = store->installation();
        QVERIFY(install);

        domain::EditAnnotation edit;
        edit.listener = install->listener;
        edit.subject = recFlac.toStdString();
        edit.at = QDateTime::currentMSecsSinceEpoch();
        edit.value = domain::RatingEdit{80};
        const auto rated = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt});
        QVERIFY(rated.has_value());

        const auto fresh = domain::CoreStore::open(pair->corePath());
        QVERIFY(fresh);
        const std::array<std::string, 3> subjects{recFlac.toStdString(), recMp3.toStdString(), authorityEntity};
        const auto views = fresh->personalViews(install->listener, subjects);
        QVERIFY(views && views->size() == 3);
        for (const auto &view : *views) {
            QCOMPARE(view.active.score, std::optional<int>(80));
        }

        md::Value occ = md::object();
        md::setMember(occ, "status", md::stringValue("resolved"));
        md::setMember(occ, "recording", md::stringValue(authorityEntity));
        md::Value disp = md::object();
        md::setMember(disp, "title", md::stringValue("Authority Canonical Song"));
        md::setMember(disp, "artist", md::stringValue("Authority Artist"));
        md::setMember(occ, "display", std::move(disp));

        domain::CreatePlaylist create;
        create.name = "Authority Interop Playlist";
        create.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occ)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(create)}, std::nullopt});
        QVERIFY(created.has_value() && created->playlistId.has_value());
        playlistId = QString::fromStdString(*created->playlistId);
        QVERIFY(fixture.shutdown());
    }

    // Export .mzt and validate with mdm-conform --profile muzaiten.
    const QString mztPath = state.filePath(u"authority-interop.mzt"_s);
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"export"_s, u"playlist"_s, playlistId, mztPath}, out, err), 0);
    QCOMPARE(runTool(conformBin, {u"--profile"_s, u"muzaiten"_s, mztPath}, out, err), 0);
    const QJsonObject confJson = QJsonDocument::fromJson(out).object();
    QCOMPARE(confJson.value(u"format"_s).toString(), u"mzt"_s);
    QCOMPARE(confJson.value(u"diagnostics"_s).toArray().size(), 0);

    // Cross-implementation lab verification: if `mahaf` is installed locally, import the
    // exported .mzt into an isolated Mahaf store and verify Mahaf holds the exact same
    // deterministic UUIDv8 authority recording ID and authority-resolution/1 evidence!
    QString mahafBin = QStandardPaths::findExecutable(u"mahaf"_s);
    if (mahafBin.isEmpty()) {
        const QString cabalMahaf = QDir::homePath() + u"/.local/share/cabal/bin/mahaf"_s;
        if (QFileInfo::exists(cabalMahaf)) mahafBin = cabalMahaf;
    }
    if (!mahafBin.isEmpty()) {
        const QString mahafState = state.filePath(u"mahaf-state"_s);
        const QString mahafStore = state.filePath(u"mahaf-store"_s);
        QVERIFY(QDir().mkpath(mahafState));
        const int impRc = runTool(mahafBin, {u"--state-root"_s, mahafState,
            u"import"_s, u"--format"_s, u"mzt"_s, mahafStore, mztPath}, out, err);
        if (impRc != 0 && (out.contains("DRAFT-MISMATCH") || err.contains("DRAFT-MISMATCH"))) {
            qInfo("Skipping optional external mahaf cross-check: installed mahaf rejected Draft 6 with DRAFT-MISMATCH (%s)",
                (err.isEmpty() ? out : err).trimmed().constData());
        } else {
            QVERIFY2(impRc == 0, QByteArray("mahaf import failed: out=" + out + " err=" + err).constData());

            const int recRc = runTool(mahafBin, {u"--state-root"_s, mahafState, u"recordings"_s, mahafStore}, out, err);
            QVERIFY2(recRc == 0, QByteArray("mahaf recordings failed: out=" + out + " err=" + err).constData());
            QVERIFY2(out.contains(QByteArray::fromStdString(authorityEntity)),
                QByteArray("Mahaf recordings output missing deterministic authority UUIDv8: " + out).constData());
        }
    }
}

void CoreAuthorityResolverTest::optInAcoustIdLookupEmitsCandidateLinksOnly()
{
    MockAuthorityServer server;
    QVERIFY(server.port() > 0);

    const QString ctlBin = QString::fromLocal8Bit(qgetenv("MUZAITEN_BINARY"));
    QVERIFY2(!ctlBin.isEmpty() && QFileInfo::exists(ctlBin), "MUZAITEN_BINARY required");

    const auto prevRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto prevGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto prevKey = qgetenv("MUZAITEN_ACOUSTID_API_KEY");
    const QScopeGuard restore([prevRoot, prevGen, prevKey] {
        qputenv("MUZAITEN_STATE_ROOT", prevRoot);
        if (prevGen.isEmpty()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", prevGen);
        if (prevKey.isEmpty()) qunsetenv("MUZAITEN_ACOUSTID_API_KEY");
        else qputenv("MUZAITEN_ACOUSTID_API_KEY", prevKey);
    });

    QTemporaryDir state, media;
    QVERIFY(state.isValid() && media.isValid());
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(state.path()));
    qunsetenv("MUZAITEN_STORE_GENERATION");
    qunsetenv("MUZAITEN_ACOUSTID_API_KEY");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    QVERIFY(initializePair(stores.profile(), generation));
    qputenv("MUZAITEN_STORE_GENERATION", QByteArray::fromStdString(generation.text()));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    QVERIFY(pair);
    const QString coreDb = coreDbFile(stores.profile(), generation);

    const QString root = media.filePath(u"Music"_s);
    const QString flacPath = root + u"/Untagged/mystery.flac"_s;
    QVERIFY(renderAudio(flacPath, {u"-c:a"_s, u"flac"_s},
        u"Mystery Track"_s, u"Unknown Performer"_s, u"Demo Tape"_s));

    QString recId;
    {
        RuntimeFixture fixture;
        QVERIFY(fixture.start({}, 10000, &generation));
        QVERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        QVERIFY(awaitScan(fixture, root));
        recId = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", u"Untagged/mystery.flac"_s);
        QVERIFY(!recId.isEmpty());
        QVERIFY(fixture.shutdown());
    }

    QByteArray out, err;
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"identity"_s, u"fingerprint"_s, u"--all"_s}, out, err), 0);

    // Without API key, lookup-acoustid refuses cleanly (opt-in only).
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"lookup-acoustid"_s, u"--pending"_s,
        u"--base-url"_s, server.acoustIdUrl(), u"--min-interval-ms"_s, u"0"_s}, out, err), 1);

    // With explicit API key, emits strictly candidate identified-by links (never accepted).
    QCOMPARE(runTool(ctlBin, {u"--json"_s, u"authority"_s, u"lookup-acoustid"_s, u"--pending"_s,
        u"--api-key"_s, u"test-key"_s, u"--base-url"_s, server.acoustIdUrl(),
        u"--min-interval-ms"_s, u"0"_s}, out, err), 0);
    const QJsonObject lookupJson = QJsonDocument::fromJson(out).object();
    QVERIFY2(lookupJson.value(u"ok"_s).toBool(), out.constData());
    QCOMPARE(lookupJson.value(u"looked_up"_s).toInt(), 1);
    QCOMPARE(lookupJson.value(u"candidate_links_added"_s).toInt(), 2);

    {
        const auto store = domain::CoreStore::open(pair->corePath());
        QVERIFY(store);
        const std::string acoustKey = std::string("acoustid/track:") + kAcoustIdTrack;
        const std::string mbidKey = std::string("musicbrainz-recording:") + kUuidSame;
        const auto acoustHeads = store->linkHeads(
            domain::LinkKey{recId.toStdString(), "identified-by", domain::LiteralTarget{acoustKey}});
        const auto mbidHeads = store->linkHeads(
            domain::LinkKey{recId.toStdString(), "identified-by", domain::LiteralTarget{mbidKey}});
        QVERIFY(acoustHeads && mbidHeads);
        QCOMPARE(acoustHeads->state, domain::LinkState::Candidate);
        QCOMPARE(mbidHeads->state, domain::LinkState::Candidate);

        // Candidate AcoustID links do NOT auto-merge or auto-accept recordings.
        const auto status = store->authorityStatus();
        QVERIFY(status);
        QCOMPARE(status->candidateAcoustIdLinks, std::size_t(2));
    }
}

QTEST_MAIN(CoreAuthorityResolverTest)
#include "test_core_authority_resolver.moc"
