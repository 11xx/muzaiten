#include "app/AppPaths.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "extensions/ExtensionTypes.h"
#include "ipc/IpcSocket.h"
#include "projections/CatalogueCompiler.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkImage.h"
#include "scrobble/ListenHistoryStore.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUuid>
#include <QVector>

#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>

#include <sys/stat.h>

namespace {

bool writeSilentWav(const QString &path, int durationMs = 2000)
{
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 sampleCount = sampleRate * static_cast<quint32>(durationMs) / 1000;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + dataBytes};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << channels << sampleRate;
    out << quint32{sampleRate * channels * (bitsPerSample / 8)};
    out << quint16{channels * (bitsPerSample / 8)} << bitsPerSample;
    out.writeRawData("data", 4);
    out << dataBytes;
    const QByteArray silence(static_cast<qsizetype>(dataBytes), '\0');
    return file.write(silence) == silence.size();
}

bool writeTaggedWav(const QString &path, const char *title, const char *artist, const char *albumArtist,
                    const char *album, const char *date, const char *trackNumber, int durationMs = 1500,
                    quint8 fillByte = 0x11)
{
    if (!QDir().mkpath(QFileInfo(path).absolutePath())) return false;
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 sampleCount = sampleRate * static_cast<quint32>(durationMs) / 1000;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);
    {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        QDataStream out(&file);
        out.setByteOrder(QDataStream::LittleEndian);
        out.writeRawData("RIFF", 4);
        out << quint32{36 + dataBytes};
        out.writeRawData("WAVEfmt ", 8);
        out << quint32{16} << quint16{1} << channels << sampleRate;
        out << quint32{sampleRate * channels * (bitsPerSample / 8)};
        out << quint16{channels * (bitsPerSample / 8)} << bitsPerSample;
        out.writeRawData("data", 4);
        out << dataBytes;
        const QByteArray pcm(static_cast<qsizetype>(dataBytes), static_cast<char>(fillByte));
        if (file.write(pcm) != pcm.size()) return false;
    }
    const QByteArray native = QFile::encodeName(path);
    TagLib::FileRef ref(native.constData(), false);
    if (ref.isNull() || ref.file() == nullptr) return false;
    TagLib::PropertyMap tags;
    tags.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
    tags.insert("ARTIST", TagLib::String(artist, TagLib::String::UTF8));
    tags.insert("ALBUMARTIST", TagLib::String(albumArtist, TagLib::String::UTF8));
    tags.insert("ALBUM", TagLib::String(album, TagLib::String::UTF8));
    tags.insert("DATE", TagLib::String(date, TagLib::String::UTF8));
    tags.insert("TRACKNUMBER", TagLib::String(trackNumber, TagLib::String::UTF8));
    tags.insert("DISCNUMBER", TagLib::String("1", TagLib::String::UTF8));
    return ref.file()->setProperties(tags).isEmpty() && ref.file()->save();
}

bool writeSolidPng(const QString &path, int width, int height, quint8 r, quint8 g, quint8 b)
{
    QByteArray rgba(width * height * 4, '\0');
    for (int i = 0; i < width * height; ++i) {
        rgba[i * 4 + 0] = static_cast<char>(r);
        rgba[i * 4 + 1] = static_cast<char>(g);
        rgba[i * 4 + 2] = static_cast<char>(b);
        rgba[i * 4 + 3] = static_cast<char>(255);
    }
    const QByteArray png = ArtworkCodec::encodePng(
        ArtworkImage{width, height, ArtworkImage::Format::Rgba8888, rgba});
    if (png.isEmpty()) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(png) == png.size();
}

QString runtimeBinaryPath()
{
    const QString fromEnv = qEnvironmentVariable("MUZAITEN_RUNTIME_BINARY").trimmed();
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv)) return fromEnv;
    const QString adjacent = QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("../muzaiten-runtime"));
    if (QFileInfo::exists(adjacent)) return QFileInfo(adjacent).canonicalFilePath();
    return {};
}

bool inIsolatedTestSession()
{
    return qEnvironmentVariable("HOME") == QLatin1String("/tmp/home")
        && qEnvironmentVariable("MUZAITEN_STATE_ROOT") == QLatin1String("/tmp/profile");
}

class JsonIpcClient {
public:
    bool connectTo(const QString &socketPath, int timeoutMs = 5000)
    {
        m_socket.connectToServer(socketPath);
        return QTest::qWaitFor([this] { return m_socket.state() == QLocalSocket::ConnectedState; }, timeoutMs);
    }

    void sendAsync(const QString &command, const QJsonObject &args = {})
    {
        QJsonObject req{{QStringLiteral("command"), command}};
        if (!args.isEmpty()) req.insert(QStringLiteral("args"), args);
        m_socket.write(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
    }

    void flush() { m_socket.flush(); }

    QVector<QJsonObject> readReplies(int expectedCount, int timeoutMs = 10000)
    {
        QVector<QJsonObject> replies;
        replies.reserve(expectedCount);
        const bool got = QTest::qWaitFor([this, &replies, expectedCount] {
            m_buf += m_socket.readAll();
            qsizetype nl = -1;
            while (replies.size() < expectedCount && (nl = m_buf.indexOf('\n')) >= 0) {
                const QByteArray line = m_buf.left(nl).trimmed();
                m_buf.remove(0, nl + 1);
                if (line.isEmpty()) continue;
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.contains(QStringLiteral("ok"))) {
                    replies.push_back(obj);
                } else {
                    m_events.push_back(obj);
                }
            }
            return replies.size() >= expectedCount;
        }, timeoutMs);
        return got ? replies : QVector<QJsonObject>{};
    }

    QJsonObject request(const QString &command, const QJsonObject &args = {}, int timeoutMs = 8000)
    {
        sendAsync(command, args);
        flush();
        const auto replies = readReplies(1, timeoutMs);
        return replies.isEmpty() ? QJsonObject{} : replies.front();
    }

    bool waitForEvent(const std::function<bool(const QJsonObject &)> &pred, int timeoutMs = 5000)
    {
        for (const QJsonObject &ev : m_events) {
            if (pred(ev)) return true;
        }
        return QTest::qWaitFor([this, &pred] {
            m_buf += m_socket.readAll();
            qsizetype nl = -1;
            while ((nl = m_buf.indexOf('\n')) >= 0) {
                const QByteArray line = m_buf.left(nl).trimmed();
                m_buf.remove(0, nl + 1);
                if (line.isEmpty()) continue;
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                m_events.push_back(obj);
                if (pred(obj)) return true;
            }
            return false;
        }, timeoutMs);
    }

    void close()
    {
        m_socket.disconnectFromServer();
        m_socket.close();
    }

private:
    QLocalSocket m_socket;
    QByteArray m_buf;
    QVector<QJsonObject> m_events;
};

struct RuntimeFixture {
    QTemporaryDir tempDir;
    QString homeDir;
    QString runDir;
    QString stateRoot;
    QString dataDir;
    QString stateDir;
    QString mediaDir;
    QString album1Dir;
    QString album2Dir;
    QString track1Path;
    QString track2Path;
    QString track3Path;
    QString track4Path;
    QString unsupportedPath;
    QString coreGeneration;
    QString socketPath;
    QByteArray prevRuntimeDir;
    bool hasPrevRuntimeDir = false;
    QProcess process;

    bool seed()
    {
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
        runDir = root.filePath(QStringLiteral("run"));
        stateRoot = root.filePath(QStringLiteral("profile"));
        dataDir = QDir(stateRoot).filePath(QStringLiteral("data"));
        stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        mediaDir = root.filePath(QStringLiteral("music"));
        album1Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistAlpha/AlbumOne"));
        album2Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistBeta/AlbumTwo"));

        for (const QString &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                 QDir(stateRoot).filePath(QStringLiteral("cache")),
                                 QDir(stateRoot).filePath(QStringLiteral("config")),
                                 root.filePath(QStringLiteral("xdg-data")),
                                 root.filePath(QStringLiteral("xdg-state")),
                                 root.filePath(QStringLiteral("xdg-cache")),
                                 root.filePath(QStringLiteral("xdg-config")),
                                 album1Dir, album2Dir}) {
            if (!QDir().mkpath(d)) return false;
        }
        ::chmod(QFile::encodeName(runDir).constData(), 0700);
        ::chmod(QFile::encodeName(QDir(stateRoot).filePath(QStringLiteral("cache"))).constData(), 0700);

        track1Path = QDir(album1Dir).filePath(QStringLiteral("01-cafe-sunrise.wav"));
        track2Path = QDir(album1Dir).filePath(QStringLiteral("02-midnight-echo.wav"));
        track3Path = QDir(album2Dir).filePath(QStringLiteral("01-neon-drift.wav"));
        unsupportedPath = QDir(album1Dir).filePath(QStringLiteral("notes.txt"));

        if (!writeSilentWav(track1Path, 2000)) return false;
        if (!writeSilentWav(track2Path, 3000)) return false;
        if (!writeSilentWav(track3Path, 2500)) return false;
        if (!writeSolidPng(QDir(album1Dir).filePath(QStringLiteral("cover.png")), 160, 160, 40, 120, 220)) return false;
        {
            QFile txt(unsupportedPath);
            if (!txt.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
            txt.write("liner notes\n");
        }

        const auto makeTrack = [](const QString &path, const QString &title, const QString &artist,
                                  const QString &albumArtist, const QString &album, const QString &date,
                                  int trackNo, qint64 durationMs, const QString &genre) {
            Track t;
            t.path = path;
            t.parentDir = QFileInfo(path).absolutePath();
            t.filename = QFileInfo(path).fileName();
            t.title = title;
            t.artistName = artist;
            t.albumArtistName = albumArtist;
            t.albumTitle = album;
            t.date = date;
            t.originalDate = date;
            t.trackNumber = trackNo;
            t.discNumber = 1;
            t.durationMs = durationMs;
            t.codec = QStringLiteral("wav");
            t.sampleRateHz = 44100;
            t.bitrateKbps = 1411;
            t.bitDepth = 16;
            t.channels = 2;
            t.fileSize = QFileInfo(path).size();
            t.fileMtime = QFileInfo(path).lastModified().toSecsSinceEpoch();
            MetadataBlob::FullMetadata meta;
            meta.codec = t.codec;
            meta.sampleRateHz = t.sampleRateHz;
            meta.bitrateKbps = t.bitrateKbps;
            meta.bitDepth = t.bitDepth;
            meta.channels = t.channels;
            meta.tags.insert(QStringLiteral("GENRE"), {genre});
            meta.tags.insert(QStringLiteral("TITLE"), {title});
            const auto encoded = MetadataBlob::encode(meta);
            t.fullMetadataBlob = encoded.data;
            t.fullMetadataRawSize = encoded.rawSize;
            return t;
        };

        const Track t1 = makeTrack(track1Path, QStringLiteral("Café Sunrise"), QStringLiteral("Artist Alpha"),
                                   QStringLiteral("Artist Alpha"), QStringLiteral("Album One"), QStringLiteral("2021"),
                                   1, 2000, QStringLiteral("Ambient"));
        const Track t2 = makeTrack(track2Path, QStringLiteral("Midnight Echo"), QStringLiteral("Artist Alpha"),
                                   QStringLiteral("Artist Alpha"), QStringLiteral("Album One"), QStringLiteral("2021"),
                                   2, 3000, QStringLiteral("Ambient"));
        const Track t3 = makeTrack(track3Path, QStringLiteral("Neon Drift"), QStringLiteral("Artist Beta"),
                                   QStringLiteral("Artist Beta"), QStringLiteral("Album Two"), QStringLiteral("2023"),
                                   1, 2500, QStringLiteral("Electronic"));

        {
            Database db(QStringLiteral("seed-ipc-v2"));
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")))) return false;
            ScanRoot sr;
            sr.name = QStringLiteral("Synthetic");
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
            if (!db.upsertTrack(t1) || !db.upsertTrack(t2) || !db.upsertTrack(t3)) return false;
        }
        {
            ListenHistoryStore history(QDir(dataDir).filePath(QStringLiteral("history.sqlite")));
            if (!history.isOpen()) return false;
            history.recordListen(t1, 1700000100, {ListenHistoryStore::LastFm});
            history.recordListen(t3, 1700000200, {ListenHistoryStore::ListenBrainz});
        }
        return true;
    }

    bool seedCore()
    {
        using namespace muzaiten::domain;
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
        runDir = root.filePath(QStringLiteral("run"));
        stateRoot = root.filePath(QStringLiteral("profile"));
        dataDir = QDir(stateRoot).filePath(QStringLiteral("data"));
        stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        mediaDir = root.filePath(QStringLiteral("music"));
        album1Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistAlpha/AlbumOne"));
        album2Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistBeta/AlbumTwo"));

        for (const QString &d : {homeDir, runDir, stateRoot, dataDir, stateDir,
                                 QDir(stateRoot).filePath(QStringLiteral("cache")),
                                 QDir(stateRoot).filePath(QStringLiteral("config")),
                                 root.filePath(QStringLiteral("xdg-data")),
                                 root.filePath(QStringLiteral("xdg-state")),
                                 root.filePath(QStringLiteral("xdg-cache")),
                                 root.filePath(QStringLiteral("xdg-config")),
                                 album1Dir, album2Dir}) {
            if (!QDir().mkpath(d)) return false;
        }
        ::chmod(QFile::encodeName(runDir).constData(), 0700);
        ::chmod(QFile::encodeName(stateRoot).constData(), 0700);
        ::chmod(QFile::encodeName(dataDir).constData(), 0700);
        ::chmod(QFile::encodeName(stateDir).constData(), 0700);
        ::chmod(QFile::encodeName(QDir(stateRoot).filePath(QStringLiteral("cache"))).constData(), 0700);

        track1Path = QDir(album1Dir).filePath(QStringLiteral("01-aurora.wav"));
        track2Path = QDir(album1Dir).filePath(QStringLiteral("02-borealis.wav"));
        track3Path = QDir(album2Dir).filePath(QStringLiteral("01-cobalt.wav"));
        track4Path = QDir(album2Dir).filePath(QStringLiteral("02-dusk.wav"));

        if (!writeTaggedWav(track1Path, "Aurora", "Artist Alpha", "Artist Alpha", "Album One", "2020", "1/2", 1500, 0x11))
            return false;
        if (!writeTaggedWav(track2Path, "Borealis", "Artist Alpha", "Artist Alpha", "Album One", "2020", "2/2", 1800, 0x22))
            return false;
        if (!writeTaggedWav(track3Path, "Cobalt", "Artist Beta", "Artist Beta", "Album Two", "2022", "1/2", 2000, 0x33))
            return false;
        if (!writeTaggedWav(track4Path, "Dusk", "Artist Beta", "Artist Beta", "Album Two", "2022", "2/2", 2200, 0x44))
            return false;

        {
            Database db(QStringLiteral("seed-ipc-v2-core"));
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")))) return false;
            ScanRoot sr;
            sr.name = QStringLiteral("CoreSynthetic");
            sr.path = mediaDir;
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
        }

        const QByteArray prevStateRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const bool hadPrevStateRoot = qEnvironmentVariableIsSet("MUZAITEN_STATE_ROOT");
        const auto restoreStateRoot = qScopeGuard([&] {
            if (hadPrevStateRoot) qputenv("MUZAITEN_STATE_ROOT", prevStateRoot);
            else qunsetenv("MUZAITEN_STATE_ROOT");
        });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(stateRoot));

        const auto profile = AppPaths::resolveProfile();
        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(profile, gen);
        if (!pair) return false;
        coreGeneration = QString::fromStdString(gen.text());

        std::optional<CoreResult<void>> opened;
        QEventLoop loop;
        DomainCoordinator coord(*pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
            opened = std::move(res);
            loop.quit();
        });
        if (!opened.has_value()) {
            QTimer::singleShot(10000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        if (!opened.has_value() || !opened->has_value()) return false;

        bool closed = false;
        coord.close([&] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        return closed;
    }

    bool start()
    {
        const QString binary = runtimeBinaryPath();
        if (binary.isEmpty()) return false;

        hasPrevRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runDir));
        socketPath = IpcSocket::serverPath(stateDir);

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        const QStringList keys = env.keys();
        for (const QString &k : keys) {
            if (k.startsWith(QLatin1String("MUZAITEN_")) || k.startsWith(QLatin1String("XDG_"))
                || k == QLatin1String("HOME")) {
                env.remove(k);
            }
        }
        const QDir root(tempDir.path());
        env.insert(QStringLiteral("HOME"), homeDir);
        env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runDir);
        env.insert(QStringLiteral("XDG_DATA_HOME"), root.filePath(QStringLiteral("xdg-data")));
        env.insert(QStringLiteral("XDG_STATE_HOME"), root.filePath(QStringLiteral("xdg-state")));
        env.insert(QStringLiteral("XDG_CACHE_HOME"), root.filePath(QStringLiteral("xdg-cache")));
        env.insert(QStringLiteral("XDG_CONFIG_HOME"), root.filePath(QStringLiteral("xdg-config")));
        env.insert(QStringLiteral("MUZAITEN_STATE_ROOT"), stateRoot);
        if (!coreGeneration.isEmpty()) {
            env.insert(QStringLiteral("MUZAITEN_STORE_GENERATION"), coreGeneration);
        }
        env.insert(QStringLiteral("MUZAITEN_DEMO_SILENT_AUDIO"), QStringLiteral("1"));
        env.insert(QStringLiteral("MUZAITEN_AUDIO_SINK"), QStringLiteral("fakesink"));
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("GIO_USE_VFS"), QStringLiteral("local"));

        QString program = binary;
        QStringList args{QStringLiteral("--state-root"), stateRoot};
        const QString dbusSession = QStandardPaths::findExecutable(QStringLiteral("dbus-run-session"));
        if (!inIsolatedTestSession() && !dbusSession.isEmpty()) {
            args.prepend(binary);
            args.prepend(QStringLiteral("--"));
            program = dbusSession;
        }
        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::SeparateChannels);
        process.start(program, args);
        if (!process.waitForStarted(5000)) return false;

        return QTest::qWaitFor([this] {
            if (process.state() != QProcess::Running || !QFileInfo::exists(socketPath)) return false;
            JsonIpcClient probe;
            if (!probe.connectTo(socketPath, 500)) return false;
            const QJsonObject rep = probe.request(QStringLiteral("runtime-info"), {}, 1500);
            probe.close();
            return rep.value(QStringLiteral("ok")).toBool() && rep.value(QStringLiteral("startup_complete")).toBool();
        }, 15000);
    }

    ~RuntimeFixture()
    {
        if (process.state() != QProcess::NotRunning) {
            JsonIpcClient stopper;
            if (stopper.connectTo(socketPath, 1000)) {
                (void)stopper.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}}, 5000);
                stopper.close();
            }
            if (!process.waitForFinished(5000)) {
                process.terminate();
                if (!process.waitForFinished(3000)) {
                    process.kill();
                    process.waitForFinished(2000);
                }
            }
        }
        if (hasPrevRuntimeDir) qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
        else qunsetenv("XDG_RUNTIME_DIR");
    }
};

} // namespace

class RuntimeIpcV2Test final : public QObject {
    Q_OBJECT

private slots:
    void fullV2SurfaceEndToEnd();
    void coreGenerationEndToEndAndPipelinedReads();
    void extensionStatusJsonSerializesDestinations();
};

void RuntimeIpcV2Test::fullV2SurfaceEndToEnd()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake & runtime-info
    const QJsonObject hello = client.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("v2-test-client")},
    });
    QVERIFY(hello.value(QStringLiteral("ok")).toBool());
    QCOMPARE(hello.value(QStringLiteral("protocol_version")).toInt(), 2);
    const QJsonArray caps = hello.value(QStringLiteral("v2_capabilities")).toArray();
    QVERIFY(caps.contains(QStringLiteral("library")));
    QVERIFY(caps.contains(QStringLiteral("search")));
    QVERIFY(caps.contains(QStringLiteral("artwork")));
    QVERIFY(caps.contains(QStringLiteral("playlists")));
    QVERIFY(caps.contains(QStringLiteral("files")));
    QVERIFY(caps.contains(QStringLiteral("history")));
    QVERIFY(caps.contains(QStringLiteral("scrobble")));
    QVERIFY(caps.contains(QStringLiteral("ratings")));
    QVERIFY(caps.contains(QStringLiteral("extensions-catalogue")));
    QVERIFY(caps.contains(QStringLiteral("radio")));
    QVERIFY(caps.contains(QStringLiteral("timebase")));

    const QJsonObject info = client.request(QStringLiteral("runtime-info"));
    QVERIFY(info.value(QStringLiteral("ok")).toBool());
    QCOMPARE(info.value(QStringLiteral("protocol_version")).toInt(), 2);
    QCOMPARE(info.value(QStringLiteral("v2_capabilities")).toArray().size(), caps.size());

    // Subscribe secondary client to v2 domains
    const QJsonObject subRep = subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{
            QStringLiteral("library"), QStringLiteral("playlists"),
            QStringLiteral("scrobble"), QStringLiteral("radio"),
            QStringLiteral("search"), QStringLiteral("artwork"),
        }},
    });
    QVERIFY(subRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(subRep.value(QStringLiteral("subscribed")).toBool());

    // 2. Enriched status + queue + trackJson
    const QJsonObject enq = client.request(QStringLiteral("queue-append"), {
        {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path}},
    });
    QVERIFY(enq.value(QStringLiteral("ok")).toBool());

    const QJsonObject queueRep = client.request(QStringLiteral("queue"));
    QVERIFY(queueRep.value(QStringLiteral("ok")).toBool());
    const QJsonArray qTracks = queueRep.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qTracks.size(), 2);
    const QJsonObject qTrack0 = qTracks.at(0).toObject();
    QCOMPARE(qTrack0.value(QStringLiteral("duration_ms")).toInteger(), qint64{2000});
    QVERIFY(!qTrack0.value(QStringLiteral("occurrence_id")).toString().isEmpty());
    QCOMPARE(qTrack0.value(QStringLiteral("album_artist")).toString(), QStringLiteral("Artist Alpha"));
    QCOMPARE(qTrack0.value(QStringLiteral("track_number")).toInt(), 1);
    QCOMPARE(qTrack0.value(QStringLiteral("disc_number")).toInt(), 1);
    QCOMPARE(qTrack0.value(QStringLiteral("date")).toString(), QStringLiteral("2021"));
    QCOMPARE(qTrack0.value(QStringLiteral("codec")).toString(), QStringLiteral("wav"));
    QCOMPARE(qTrack0.value(QStringLiteral("sample_rate_hz")).toInt(), 44100);
    QCOMPARE(qTrack0.value(QStringLiteral("bitrate_kbps")).toInt(), 1411);
    QCOMPARE(qTrack0.value(QStringLiteral("bit_depth")).toInt(), 16);
    QVERIFY(!qTrack0.value(QStringLiteral("artwork_key")).toString().isEmpty());
    QCOMPARE(qTrack0.value(QStringLiteral("parent_dir")).toString(), fx.album1Dir);

    const QJsonObject statusRep = client.request(QStringLiteral("status"));
    QVERIFY(statusRep.value(QStringLiteral("ok")).toBool());
    const QJsonObject tb = statusRep.value(QStringLiteral("timebase")).toObject();
    QVERIFY(tb.contains(QStringLiteral("position_ms")));
    QVERIFY(tb.contains(QStringLiteral("duration_ms")));
    QVERIFY(tb.contains(QStringLiteral("rate")));
    QVERIFY(tb.contains(QStringLiteral("monotonic_at_ms")));
    QVERIFY(!tb.value(QStringLiteral("state")).toString().isEmpty());
    QVERIFY(statusRep.contains(QStringLiteral("play_next_insert_index")));
    QVERIFY(statusRep.value(QStringLiteral("queue_source")).isObject());
    QVERIFY(statusRep.value(QStringLiteral("stop_after")).isObject());
    QVERIFY(statusRep.contains(QStringLiteral("library_shuffle_percent")));
    QVERIFY(statusRep.contains(QStringLiteral("radio_shuffle_percent")));
    QVERIFY(statusRep.contains(QStringLiteral("can_undo")));
    QVERIFY(statusRep.contains(QStringLiteral("can_redo")));
    QVERIFY(statusRep.contains(QStringLiteral("artwork_key")));
    QVERIFY(statusRep.contains(QStringLiteral("artwork_path")));

    // 3. Library browse (artists, albums, tracks, track-details, roots, scan-status)
    const QJsonObject artistsRep = client.request(QStringLiteral("library-artists"), {
        {QStringLiteral("sort"), QStringLiteral("name")},
        {QStringLiteral("dir"), QStringLiteral("asc")},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 1},
    });
    QVERIFY(artistsRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(artistsRep.value(QStringLiteral("total_count")).toInt(), 2);
    QCOMPARE(artistsRep.value(QStringLiteral("artists")).toArray().size(), 1);
    QVERIFY(artistsRep.value(QStringLiteral("has_more")).toBool());
    QCOMPARE(artistsRep.value(QStringLiteral("artists")).toArray().at(0).toObject().value(QStringLiteral("name")).toString(),
             QStringLiteral("Artist Alpha"));

    const QJsonObject albumsRep = client.request(QStringLiteral("library-albums"), {
        {QStringLiteral("artist"), QStringLiteral("Artist Alpha")},
    });
    QVERIFY(albumsRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(albumsRep.value(QStringLiteral("total_count")).toInt(), 1);
    const QJsonObject alb0 = albumsRep.value(QStringLiteral("albums")).toArray().at(0).toObject();
    QCOMPARE(alb0.value(QStringLiteral("title")).toString(), QStringLiteral("Album One"));
    QCOMPARE(alb0.value(QStringLiteral("track_count")).toInt(), 2);
    QCOMPARE(alb0.value(QStringLiteral("representative_dir")).toString(), fx.album1Dir);
    QVERIFY(!alb0.value(QStringLiteral("artwork_token")).toString().isEmpty());

    const QJsonObject tracksRep = client.request(QStringLiteral("library-tracks"), {
        {QStringLiteral("artist"), QStringLiteral("Artist Alpha")},
        {QStringLiteral("sort"), QStringLiteral("title")},
        {QStringLiteral("dir"), QStringLiteral("desc")},
    });
    QVERIFY(tracksRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(tracksRep.value(QStringLiteral("total_count")).toInt(), 2);
    QCOMPARE(tracksRep.value(QStringLiteral("tracks")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
             QStringLiteral("Midnight Echo"));

    const QJsonObject detailsRep = client.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), fx.track1Path},
    });
    QVERIFY(detailsRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(detailsRep.value(QStringLiteral("found")).toBool());
    QCOMPARE(detailsRep.value(QStringLiteral("audio")).toObject().value(QStringLiteral("sample_rate_hz")).toInt(), 44100);
    QVERIFY(detailsRep.value(QStringLiteral("genres")).toArray().contains(QStringLiteral("Ambient")));

    const QJsonObject rootsRep = client.request(QStringLiteral("library-roots-list"));
    QVERIFY(rootsRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(rootsRep.value(QStringLiteral("roots")).toArray().size(), 1);

    const QJsonObject scanStatusRep = client.request(QStringLiteral("library-scan-status"));
    QVERIFY(scanStatusRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(scanStatusRep.contains(QStringLiteral("running")));

    // 4. Search (UTF-8 byte-offset spans, timing_us, narrowing cache hit)
    const QJsonObject searchRep = client.request(QStringLiteral("search-query"), {
        {QStringLiteral("query"), QStringLiteral("cafe")},
        {QStringLiteral("include_spans"), true},
        {QStringLiteral("query_id"), 42},
    });
    QVERIFY2(searchRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(searchRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(searchRep.value(QStringLiteral("query_id")).toInteger(), qint64{42});
    QCOMPARE(searchRep.value(QStringLiteral("indexed_tracks")).toInt(), 3);
    QCOMPARE(searchRep.value(QStringLiteral("total_matches")).toInt(), 1);
    const QJsonObject hit0 = searchRep.value(QStringLiteral("results")).toArray().at(0).toObject();
    QCOMPARE(hit0.value(QStringLiteral("track")).toObject().value(QStringLiteral("title")).toString(),
             QStringLiteral("Café Sunrise"));
    // "Café" in UTF-8 is 5 bytes ('C', 'a', 'f', 0xC3, 0xA9), so span must be [0, 5]!
    const QJsonArray titleSpans = hit0.value(QStringLiteral("spans")).toObject().value(QStringLiteral("title")).toArray();
    QVERIFY(!titleSpans.isEmpty());
    QCOMPARE(titleSpans.at(0).toArray().at(0).toInt(), 0);
    QCOMPARE(titleSpans.at(0).toArray().at(1).toInt(), 5);
    const QJsonObject timing = searchRep.value(QStringLiteral("timing_us")).toObject();
    QVERIFY(timing.contains(QStringLiteral("parse_us")));
    QVERIFY(timing.contains(QStringLiteral("match_us")));
    QVERIFY(timing.contains(QStringLiteral("spans_us")));
    QVERIFY(timing.contains(QStringLiteral("total_us")));
    QVERIFY(timing.contains(QStringLiteral("narrowing_cache_hit")));

    // Narrowing query reuses NarrowingCache
    const QJsonObject narrowRep = client.request(QStringLiteral("search-query"), {
        {QStringLiteral("query"), QStringLiteral("cafe sun")},
    });
    QVERIFY(narrowRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(narrowRep.value(QStringLiteral("total_matches")).toInt(), 1);
    QVERIFY(narrowRep.value(QStringLiteral("timing_us")).toObject().value(QStringLiteral("narrowing_cache_hit")).toBool());

    const QJsonObject searchStatus = client.request(QStringLiteral("search-status"));
    QVERIFY(searchStatus.value(QStringLiteral("ok")).toBool());
    QCOMPARE(searchStatus.value(QStringLiteral("indexed_tracks")).toInt(), 3);

    // 5. Artwork (path materialization + base64 delivery + cache status)
    const QJsonObject artPathRep = client.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("local")},
        {QStringLiteral("directory"), fx.album1Dir},
        {QStringLiteral("size"), 200},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    });
    QVERIFY2(artPathRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(artPathRep).toJson(QJsonDocument::Compact)));
    QVERIFY(artPathRep.value(QStringLiteral("hit")).toBool());
    QCOMPARE(artPathRep.value(QStringLiteral("mime")).toString(), QStringLiteral("image/png"));
    const QString materializedPath = artPathRep.value(QStringLiteral("path")).toString();
    QVERIFY(QFileInfo::exists(materializedPath));
    {
        QFile pngFile(materializedPath);
        QVERIFY(pngFile.open(QIODevice::ReadOnly));
        const QByteArray bytes = pngFile.readAll();
        QVERIFY(bytes.startsWith(QByteArray("\x89PNG\r\n\x1a\n", 8)));
        QVERIFY(ArtworkCodec::decodePngSize(bytes).has_value());
    }

    const QJsonObject artB64Rep = client.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("local")},
        {QStringLiteral("directory"), fx.album1Dir},
        {QStringLiteral("size"), 200},
        {QStringLiteral("delivery"), QStringLiteral("base64")},
    });
    QVERIFY(artB64Rep.value(QStringLiteral("ok")).toBool());
    QVERIFY(artB64Rep.value(QStringLiteral("hit")).toBool());
    const QByteArray decodedPng = QByteArray::fromBase64(artB64Rep.value(QStringLiteral("bytes_b64")).toString().toLatin1());
    QVERIFY(decodedPng.startsWith(QByteArray("\x89PNG\r\n\x1a\n", 8)));
    QVERIFY(ArtworkCodec::decodePngSize(decodedPng).has_value());

    const QJsonObject artCacheStatus = client.request(QStringLiteral("artwork-cache-status"));
    QVERIFY(artCacheStatus.value(QStringLiteral("ok")).toBool());
    QVERIFY(artCacheStatus.contains(QStringLiteral("covers")));

    // 6. Queue extras, stop-after, shuffle-percent
    const QJsonObject playNextRep = client.request(QStringLiteral("queue-play-next"), {
        {QStringLiteral("paths"), QJsonArray{fx.track3Path, fx.track3Path}},
    });
    QVERIFY(playNextRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(playNextRep.value(QStringLiteral("added")).toInt(), 2);

    const QJsonObject dedupRep = client.request(QStringLiteral("queue-deduplicate"));
    QVERIFY(dedupRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(dedupRep.value(QStringLiteral("removed")).toInt(), 1);

    const QJsonObject collapseRep = client.request(QStringLiteral("queue-collapse-play-next"));
    QVERIFY(collapseRep.value(QStringLiteral("ok")).toBool());

    const QJsonObject stopAfterRep = client.request(QStringLiteral("stop-after-set"), {
        {QStringLiteral("kind"), QStringLiteral("completions")},
        {QStringLiteral("value"), 2},
    });
    QVERIFY(stopAfterRep.value(QStringLiteral("ok")).toBool());
    const QJsonObject saObj = stopAfterRep.value(QStringLiteral("status")).toObject().value(QStringLiteral("stop_after")).toObject();
    QVERIFY(saObj.value(QStringLiteral("active")).toBool());
    QCOMPARE(saObj.value(QStringLiteral("kind")).toString(), QStringLiteral("completions"));
    QCOMPARE(saObj.value(QStringLiteral("remaining_tracks")).toInt(), 2);
    QVERIFY(client.request(QStringLiteral("stop-after-set"), {{QStringLiteral("kind"), QStringLiteral("none")}}).value(QStringLiteral("ok")).toBool());

    const QJsonObject shufflePctRep = client.request(QStringLiteral("shuffle-percent"), {
        {QStringLiteral("library_percent"), 35},
        {QStringLiteral("radio_percent"), 65},
    });
    QVERIFY(shufflePctRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(shufflePctRep.value(QStringLiteral("library_shuffle_percent")).toInt(), 35);
    QCOMPARE(shufflePctRep.value(QStringLiteral("radio_shuffle_percent")).toInt(), 65);

    // 7. Playlists & Queue Snapshots
    const QJsonObject plCreate = client.request(QStringLiteral("playlist-create"), {
        {QStringLiteral("name"), QStringLiteral("Favorites")},
        {QStringLiteral("comment"), QStringLiteral("Test list")},
        {QStringLiteral("paths"), QJsonArray{fx.track1Path}},
    });
    QVERIFY(plCreate.value(QStringLiteral("ok")).toBool());
    const qint64 plId = plCreate.value(QStringLiteral("id")).toInteger();
    QVERIFY(plId > 0);

    const QJsonObject plAdd = client.request(QStringLiteral("playlist-add-items"), {
        {QStringLiteral("id"), plId},
        {QStringLiteral("paths"), QJsonArray{fx.track2Path}},
    });
    QVERIFY(plAdd.value(QStringLiteral("ok")).toBool());
    QCOMPARE(plAdd.value(QStringLiteral("added")).toInt(), 1);

    const QJsonObject plList = client.request(QStringLiteral("playlists-list"));
    QVERIFY(plList.value(QStringLiteral("ok")).toBool());
    QCOMPARE(plList.value(QStringLiteral("playlists")).toArray().size(), 1);
    QCOMPARE(plList.value(QStringLiteral("playlists")).toArray().at(0).toObject().value(QStringLiteral("track_count")).toInt(), 2);

    const QJsonObject plTracks = client.request(QStringLiteral("playlist-tracks"), {{QStringLiteral("id"), plId}});
    QVERIFY(plTracks.value(QStringLiteral("ok")).toBool());
    QCOMPARE(plTracks.value(QStringLiteral("total_count")).toInt(), 2);

    const QJsonObject plRename = client.request(QStringLiteral("playlist-rename"), {
        {QStringLiteral("id"), plId},
        {QStringLiteral("name"), QStringLiteral("Renamed Favorites")},
    });
    QVERIFY(plRename.value(QStringLiteral("ok")).toBool());

    const QJsonObject plDelete = client.request(QStringLiteral("playlist-delete"), {{QStringLiteral("id"), plId}});
    QVERIFY(plDelete.value(QStringLiteral("ok")).toBool());

    const QJsonObject snapSave = client.request(QStringLiteral("queue-snapshot-save-as"), {
        {QStringLiteral("name"), QStringLiteral("Saved Queue 1")},
    });
    QVERIFY(snapSave.value(QStringLiteral("ok")).toBool());
    const QJsonObject snapList = client.request(QStringLiteral("queue-snapshots-list"));
    QVERIFY(snapList.value(QStringLiteral("ok")).toBool());
    const QJsonArray savedSnaps = snapList.value(QStringLiteral("saved")).toArray();
    QVERIFY(savedSnaps.size() >= 1);
    const QString savedSnapKey = savedSnaps.at(0).toObject().value(QStringLiteral("key")).toString();
    QVERIFY(!savedSnapKey.isEmpty());

    const QJsonObject snapTracks = client.request(QStringLiteral("queue-snapshot-tracks"), {
        {QStringLiteral("key"), savedSnapKey},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 10},
    });
    QVERIFY(snapTracks.value(QStringLiteral("ok")).toBool());
    QCOMPARE(snapTracks.value(QStringLiteral("name")).toString(), QStringLiteral("Saved Queue 1"));
    QVERIFY(snapTracks.value(QStringLiteral("total_count")).toInt() >= 2);
    QCOMPARE(snapTracks.value(QStringLiteral("tracks")).toArray().size(),
             snapTracks.value(QStringLiteral("total_count")).toInt());

    // Queue autoplay and live-mirror toggles
    const QJsonObject autoplayOn = client.request(QStringLiteral("queue-set-autoplay"), {
        {QStringLiteral("enabled"), true},
    });
    QVERIFY(autoplayOn.value(QStringLiteral("ok")).toBool());
    QCOMPARE(autoplayOn.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(autoplayOn.value(QStringLiteral("status")).toObject().value(QStringLiteral("autoplay")).toBool(), true);
    QCOMPARE(client.request(QStringLiteral("status")).value(QStringLiteral("autoplay")).toBool(), true);

    const QJsonObject autoplayOff = client.request(QStringLiteral("queue-set-autoplay"), {
        {QStringLiteral("enabled"), false},
    });
    QVERIFY(autoplayOff.value(QStringLiteral("ok")).toBool());
    QCOMPARE(autoplayOff.value(QStringLiteral("status")).toObject().value(QStringLiteral("autoplay")).toBool(), false);

    const QJsonObject mirrorOn = client.request(QStringLiteral("queue-set-live-mirror"), {
        {QStringLiteral("enabled"), true},
    });
    QVERIFY(mirrorOn.value(QStringLiteral("ok")).toBool());
    QCOMPARE(mirrorOn.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(mirrorOn.value(QStringLiteral("status")).toObject()
                 .value(QStringLiteral("queue_source")).toObject()
                 .value(QStringLiteral("live_mirror")).toBool(), true);
    QCOMPARE(client.request(QStringLiteral("status"))
                 .value(QStringLiteral("queue_source")).toObject()
                 .value(QStringLiteral("live_mirror")).toBool(), true);

    const QJsonObject mirrorOff = client.request(QStringLiteral("queue-set-live-mirror"), {
        {QStringLiteral("enabled"), false},
    });
    QVERIFY(mirrorOff.value(QStringLiteral("ok")).toBool());
    QCOMPARE(mirrorOff.value(QStringLiteral("status")).toObject()
                 .value(QStringLiteral("queue_source")).toObject()
                 .value(QStringLiteral("live_mirror")).toBool(), false);

    // 8. Files (roots + library mode + system mode)
    const QJsonObject filesRoots = client.request(QStringLiteral("files-roots"));
    QVERIFY(filesRoots.value(QStringLiteral("ok")).toBool());
    QCOMPARE(filesRoots.value(QStringLiteral("library_roots")).toArray().size(), 1);
    QVERIFY(!filesRoots.value(QStringLiteral("home_dir")).toString().isEmpty());

    const QJsonObject filesLib = client.request(QStringLiteral("files-list"), {
        {QStringLiteral("mode"), QStringLiteral("library")},
        {QStringLiteral("directory"), fx.album1Dir},
    });
    QVERIFY(filesLib.value(QStringLiteral("ok")).toBool());
    QCOMPARE(filesLib.value(QStringLiteral("tracks")).toArray().size(), 2);

    const QJsonObject filesSys = client.request(QStringLiteral("files-list"), {
        {QStringLiteral("mode"), QStringLiteral("system")},
        {QStringLiteral("directory"), fx.album1Dir},
        {QStringLiteral("show_unsupported"), true},
    });
    QVERIFY(filesSys.value(QStringLiteral("ok")).toBool());
    QCOMPARE(filesSys.value(QStringLiteral("tracks")).toArray().size(), 2);
    QVERIFY(filesSys.value(QStringLiteral("unsupported_files")).toArray().size() >= 1);

    // 9. History & Scrobblers
    const QJsonObject histList = client.request(QStringLiteral("history-list"), {
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 10},
    });
    QVERIFY(histList.value(QStringLiteral("ok")).toBool());
    const int totalListens = histList.value(QStringLiteral("total_listens")).toInt();
    QVERIFY(totalListens >= 2);
    QCOMPARE(histList.value(QStringLiteral("rows")).toArray().size(), totalListens);

    const QJsonObject histFiltered = client.request(QStringLiteral("history-list"), {
        {QStringLiteral("filter"), QStringLiteral("Café")},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 10},
    });
    QVERIFY(histFiltered.value(QStringLiteral("ok")).toBool());
    QVERIFY(histFiltered.value(QStringLiteral("total_listens")).toInt() >= 1);

    const QJsonObject histStats = client.request(QStringLiteral("history-stats"));
    QVERIFY(histStats.value(QStringLiteral("ok")).toBool());
    QCOMPARE(histStats.value(QStringLiteral("total_listens")).toInt(), totalListens);

    const QJsonObject scrobStatus = client.request(QStringLiteral("scrobblers-status"));
    QVERIFY(scrobStatus.value(QStringLiteral("ok")).toBool());
    QVERIFY(scrobStatus.value(QStringLiteral("destinations")).toArray().size() >= 2);
    QVERIFY(scrobStatus.value(QStringLiteral("backfill")).isObject());

    const QJsonObject setOff = client.request(QStringLiteral("scrobblers-set-offline"), {
        {QStringLiteral("offline"), true},
    });
    QVERIFY(setOff.value(QStringLiteral("ok")).toBool());
    QCOMPARE(setOff.value(QStringLiteral("offline")).toBool(), true);
    QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
        return ev.value(QStringLiteral("domain")) == QLatin1String("scrobble");
    }));

    // 10. Rate by path, rate-album, track-flags-set + track-flags-get
    const QJsonObject rateRep = client.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), fx.track1Path},
        {QStringLiteral("rating"), 80},
    });
    QVERIFY(rateRep.value(QStringLiteral("ok")).toBool());
    const QJsonObject ratedDetails = client.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), fx.track1Path},
    });
    QCOMPARE(ratedDetails.value(QStringLiteral("rating")).toObject().value(QStringLiteral("effective_rating")).toInt(), 80);

    const QJsonObject rateAlbRep = client.request(QStringLiteral("rate-album"), {
        {QStringLiteral("album_artist"), QStringLiteral("Artist Alpha")},
        {QStringLiteral("album_title"), QStringLiteral("Album One")},
        {QStringLiteral("rating"), 90},
    });
    QVERIFY(rateAlbRep.value(QStringLiteral("ok")).toBool());
    const QJsonObject albumsAfterRate = client.request(QStringLiteral("library-albums"), {
        {QStringLiteral("artist"), QStringLiteral("Artist Alpha")},
    });
    QCOMPARE(albumsAfterRate.value(QStringLiteral("albums")).toArray().at(0).toObject()
                 .value(QStringLiteral("effective_rating")).toInt(), 90);

    const QJsonObject flagsSet = client.request(QStringLiteral("track-flags-set"), {
        {QStringLiteral("paths"), QJsonArray{fx.track1Path}},
        {QStringLiteral("flag"), QStringLiteral("never_radio")},
        {QStringLiteral("on"), true},
    });
    QVERIFY(flagsSet.value(QStringLiteral("ok")).toBool());
    const QJsonObject flagsGet = client.request(QStringLiteral("track-flags-get"), {
        {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path}},
    });
    QVERIFY(flagsGet.value(QStringLiteral("ok")).toBool());
    const QJsonObject flagsMap = flagsGet.value(QStringLiteral("flags")).toObject();
    QVERIFY(flagsMap.value(fx.track1Path).toObject().value(QStringLiteral("never_radio")).toBool());
    QVERIFY(!flagsMap.value(fx.track2Path).toObject().value(QStringLiteral("never_radio")).toBool());

    // 11. Radio status & config-set
    const QJsonObject radioStatus = client.request(QStringLiteral("radio-status"));
    QVERIFY(radioStatus.value(QStringLiteral("ok")).toBool());
    QCOMPARE(radioStatus.value(QStringLiteral("active")).toBool(), false);
    QVERIFY(!radioStatus.value(QStringLiteral("profiles")).toArray().isEmpty());

    const QJsonObject radioCfg = client.request(QStringLiteral("radio-config-set"), {
        {QStringLiteral("exploration"), 55},
        {QStringLiteral("batch_size"), 20},
        {QStringLiteral("refill_threshold"), 7},
    });
    QVERIFY(radioCfg.value(QStringLiteral("ok")).toBool());
    QCOMPARE(radioCfg.value(QStringLiteral("exploration")).toInt(), 55);
    QCOMPARE(radioCfg.value(QStringLiteral("batch_size")).toInt(), 20);
    QCOMPARE(radioCfg.value(QStringLiteral("refill_threshold")).toInt(), 7);

    // Clean shutdown with wait: true confirms all resident subsystems drain cleanly.
    const QJsonObject shutdownRep = client.request(QStringLiteral("runtime-shutdown"), {
        {QStringLiteral("wait"), true},
    });
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::coreGenerationEndToEndAndPipelinedReads()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");
    QVERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));

    const QJsonObject hello = client.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("v2-core-test")},
    });
    QVERIFY(hello.value(QStringLiteral("ok")).toBool());

    // Scan the 4 tagged WAV tracks into the Core store.
    const QJsonObject scanStart = client.request(QStringLiteral("library-scan-start"));
    QVERIFY2(scanStart.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(scanStart).toJson(QJsonDocument::Compact)));

    const bool scanDone = QTest::qWaitFor([&] {
        const QJsonObject st = client.request(QStringLiteral("library-scan-status"));
        return st.value(QStringLiteral("ok")).toBool()
            && !st.value(QStringLiteral("running")).toBool()
            && st.value(QStringLiteral("last_outcome")).isObject();
    }, 15000);
    QVERIFY2(scanDone, "Core library scan did not finish in time");

    // Verify Core browse BEFORE catalogue.idx exists (heap BrowseIndex sliced fallback).
    {
        const QJsonObject artistsRep = client.request(QStringLiteral("library-artists"));
        QVERIFY2(artistsRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(artistsRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(artistsRep.value(QStringLiteral("total_count")).toInt(), 2);

        const QJsonObject albumsRep = client.request(QStringLiteral("library-albums"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("sort"), QStringLiteral("title")},
            {QStringLiteral("dir"), QStringLiteral("asc")},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 10},
        });
        QVERIFY2(albumsRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(albumsRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(albumsRep.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(albumsRep.value(QStringLiteral("albums")).toArray().size(), 2);

        const QJsonObject tracksRep = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("sort"), QStringLiteral("title")},
            {QStringLiteral("dir"), QStringLiteral("asc")},
            {QStringLiteral("offset"), 1},
            {QStringLiteral("limit"), 2},
        });
        QVERIFY2(tracksRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(tracksRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(tracksRep.value(QStringLiteral("total_count")).toInt(), 4);
        QCOMPARE(tracksRep.value(QStringLiteral("offset")).toInt(), 1);
        QCOMPARE(tracksRep.value(QStringLiteral("tracks")).toArray().size(), 2);
        QVERIFY(tracksRep.value(QStringLiteral("has_more")).toBool());
        QCOMPARE(tracksRep.value(QStringLiteral("tracks")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Borealis"));
        QCOMPARE(tracksRep.value(QStringLiteral("tracks")).toArray().at(1).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Cobalt"));
    }

    // Create a Core playlist with 2 tracks.
    const QJsonObject plCreate = client.request(QStringLiteral("playlist-create"), {
        {QStringLiteral("name"), QStringLiteral("Core Favorites")},
        {QStringLiteral("comment"), QStringLiteral("Core test playlist")},
        {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track3Path}},
    });
    QVERIFY2(plCreate.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(plCreate).toJson(QJsonDocument::Compact)));
    QVERIFY(plCreate.value(QStringLiteral("is_core")).toBool());
    const QString plCoreId = plCreate.value(QStringLiteral("core_id")).toString();
    QVERIFY(!plCoreId.isEmpty());

    // Trigger SearchWorker to compile the mapped catalogue-<gen>.idx projection.
    const QJsonObject searchRep = client.request(QStringLiteral("search-query"), {
        {QStringLiteral("query"), QStringLiteral("aurora")},
    }, 15000);
    QVERIFY2(searchRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(searchRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(searchRep.value(QStringLiteral("indexed_tracks")).toInt(), 4);

    const QString projectionPath = QDir(QDir(fx.stateRoot).filePath(QStringLiteral("cache/projections")))
        .filePath(QStringLiteral("catalogue-%1.idx").arg(fx.coreGeneration));
    QVERIFY2(QFileInfo::exists(projectionPath), qPrintable(QStringLiteral("Expected projection file at %1").arg(projectionPath)));

    // Verify zero-copy mappedBrowse path for all-artists albums, tracks (filtered/sorted/sliced),
    // and playlists-list (includeItems=false).
    {
        const QJsonObject albumsAll = client.request(QStringLiteral("library-albums"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("sort"), QStringLiteral("title")},
            {QStringLiteral("dir"), QStringLiteral("desc")},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 1},
        });
        QVERIFY2(albumsAll.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(albumsAll).toJson(QJsonDocument::Compact)));
        QCOMPARE(albumsAll.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(albumsAll.value(QStringLiteral("albums")).toArray().size(), 1);
        QVERIFY(albumsAll.value(QStringLiteral("has_more")).toBool());
        QCOMPARE(albumsAll.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Album Two"));

        const QJsonObject tracksSliced = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("sort"), QStringLiteral("title")},
            {QStringLiteral("dir"), QStringLiteral("desc")},
            {QStringLiteral("offset"), 1},
            {QStringLiteral("limit"), 2},
        });
        QVERIFY2(tracksSliced.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(tracksSliced).toJson(QJsonDocument::Compact)));
        QCOMPARE(tracksSliced.value(QStringLiteral("total_count")).toInt(), 4);
        QCOMPARE(tracksSliced.value(QStringLiteral("tracks")).toArray().size(), 2);
        QVERIFY(tracksSliced.value(QStringLiteral("has_more")).toBool());
        QCOMPARE(tracksSliced.value(QStringLiteral("tracks")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Cobalt"));
        QCOMPARE(tracksSliced.value(QStringLiteral("tracks")).toArray().at(1).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Borealis"));

        const QJsonObject tracksFiltered = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("filter"), QStringLiteral("beta")},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 10},
        });
        QVERIFY(tracksFiltered.value(QStringLiteral("ok")).toBool());
        QCOMPARE(tracksFiltered.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(tracksFiltered.value(QStringLiteral("tracks")).toArray().size(), 2);

        const QJsonObject plList = client.request(QStringLiteral("playlists-list"));
        QVERIFY2(plList.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(plList).toJson(QJsonDocument::Compact)));
        const QJsonArray pls = plList.value(QStringLiteral("playlists")).toArray();
        QCOMPARE(pls.size(), 1);
        QCOMPARE(pls.at(0).toObject().value(QStringLiteral("core_id")).toString(), plCoreId);
        QCOMPARE(pls.at(0).toObject().value(QStringLiteral("track_count")).toInt(), 2);
        QVERIFY(pls.at(0).toObject().value(QStringLiteral("is_core")).toBool());
    }

    // Concurrent pipelined v2 reads sent back-to-back without waiting between sends:
    // verify ALL 5 replies succeed with zero cross-RPC cancellation.
    {
        client.sendAsync(QStringLiteral("library-artists"));
        client.sendAsync(QStringLiteral("library-albums"), {{QStringLiteral("artist"), QString{}}, {QStringLiteral("limit"), 50}});
        client.sendAsync(QStringLiteral("library-tracks"), {{QStringLiteral("artist"), QString{}}, {QStringLiteral("offset"), 0}, {QStringLiteral("limit"), 50}});
        client.sendAsync(QStringLiteral("playlists-list"));
        client.sendAsync(QStringLiteral("scrobblers-status"));
        client.flush();

        const QVector<QJsonObject> replies = client.readReplies(5, 15000);
        QCOMPARE(replies.size(), 5);
        bool sawArtists = false, sawAlbums = false, sawTracks = false, sawPlaylists = false, sawScrobblers = false;
        for (const QJsonObject &rep : replies) {
            QVERIFY2(rep.value(QStringLiteral("ok")).toBool(),
                     qPrintable(QJsonDocument(rep).toJson(QJsonDocument::Compact)));
            if (rep.contains(QStringLiteral("artists"))) {
                sawArtists = true;
                QCOMPARE(rep.value(QStringLiteral("total_count")).toInt(), 2);
            } else if (rep.contains(QStringLiteral("albums"))) {
                sawAlbums = true;
                QCOMPARE(rep.value(QStringLiteral("total_count")).toInt(), 2);
            } else if (rep.contains(QStringLiteral("tracks"))) {
                sawTracks = true;
                QCOMPARE(rep.value(QStringLiteral("total_count")).toInt(), 4);
            } else if (rep.contains(QStringLiteral("playlists"))) {
                sawPlaylists = true;
                QCOMPARE(rep.value(QStringLiteral("playlists")).toArray().size(), 1);
            } else if (rep.contains(QStringLiteral("destinations"))) {
                sawScrobblers = true;
            }
        }
        QVERIFY(sawArtists && sawAlbums && sawTracks && sawPlaylists && sawScrobblers);
    }

    // Auto-saved queue snapshots: queue 2 tracks at index 1, then replace via playlist-play
    // so Core captures an unnamed auto-saved backlog snapshot.
    {
        const QJsonObject repQueue = client.request(QStringLiteral("queue-replace"), {
            {QStringLiteral("paths"), QJsonArray{fx.track2Path, fx.track4Path}},
            {QStringLiteral("index"), 1},
            {QStringLiteral("play"), false},
        });
        QVERIFY2(repQueue.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(repQueue).toJson(QJsonDocument::Compact)));

        const QJsonObject plPlay = client.request(QStringLiteral("playlist-play"), {
            {QStringLiteral("core_id"), plCoreId},
            {QStringLiteral("index"), 0},
        });
        QVERIFY2(plPlay.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(plPlay).toJson(QJsonDocument::Compact)));

        QJsonObject autoSnap;
        const bool gotAutoSnap = QTest::qWaitFor([&] {
            const QJsonObject list = client.request(QStringLiteral("queue-snapshots-list"));
            if (!list.value(QStringLiteral("ok")).toBool()) return false;
            const QJsonArray backlog = list.value(QStringLiteral("backlog")).toArray();
            if (backlog.isEmpty()) return false;
            autoSnap = backlog.at(0).toObject();
            return true;
        }, 10000);
        QVERIFY2(gotAutoSnap, "Expected unnamed auto-saved queue snapshot in Core backlog");
        QVERIFY(!autoSnap.value(QStringLiteral("name")).toString().trimmed().isEmpty());
        QVERIFY(autoSnap.value(QStringLiteral("name")).toString().startsWith(QLatin1String("Saved queue")));
        QCOMPARE(autoSnap.value(QStringLiteral("current_index")).toInt(), 1);
        QCOMPARE(autoSnap.value(QStringLiteral("track_count")).toInt(), 2);

        const QString snapKey = autoSnap.value(QStringLiteral("key")).toString();
        QVERIFY(!snapKey.isEmpty());
        const QJsonObject tracksRep = client.request(QStringLiteral("queue-snapshot-tracks"), {
            {QStringLiteral("key"), snapKey},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 10},
        });
        QVERIFY2(tracksRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(tracksRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(tracksRep.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(tracksRep.value(QStringLiteral("current_index")).toInt(), 1);
        QCOMPARE(tracksRep.value(QStringLiteral("name")).toString(), autoSnap.value(QStringLiteral("name")).toString());
        const QJsonArray snapTracks = tracksRep.value(QStringLiteral("tracks")).toArray();
        QCOMPARE(snapTracks.size(), 2);
        QCOMPARE(snapTracks.at(0).toObject().value(QStringLiteral("path")).toString(), fx.track2Path);
        QCOMPARE(snapTracks.at(1).toObject().value(QStringLiteral("path")).toString(), fx.track4Path);

        const QJsonObject pagedRep = client.request(QStringLiteral("queue-snapshot-tracks"), {
            {QStringLiteral("key"), snapKey},
            {QStringLiteral("offset"), 1},
            {QStringLiteral("limit"), 1},
        });
        QVERIFY(pagedRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(pagedRep.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(pagedRep.value(QStringLiteral("has_more")).toBool(), false);
        QCOMPARE(pagedRep.value(QStringLiteral("tracks")).toArray().size(), 1);
        QCOMPARE(pagedRep.value(QStringLiteral("tracks")).toArray().at(0).toObject().value(QStringLiteral("path")).toString(),
                 fx.track4Path);
    }

    // Extension catalogue open on unavailable extension must fail immediately (no dead route_id),
    // and browsing a missing/closed route must signal route_closed: true.
    {
        const QJsonObject badOpen = client.request(QStringLiteral("extension-catalogue-open"), {
            {QStringLiteral("extension_id"), QStringLiteral("org.example.missing")},
            {QStringLiteral("destination"), QStringLiteral("home")},
        });
        QCOMPARE(badOpen.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(badOpen.value(QStringLiteral("code")).toString(), QStringLiteral("capability_denied"));
        QVERIFY(!badOpen.contains(QStringLiteral("route_id")));

        const QJsonObject badBrowse = client.request(QStringLiteral("extension-catalogue-browse"), {
            {QStringLiteral("route_id"), QUuid::createUuid().toString(QUuid::WithoutBraces)},
        });
        QCOMPARE(badBrowse.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(badBrowse.value(QStringLiteral("route_closed")).toBool(), true);
    }

    const QJsonObject shutdownRep = client.request(QStringLiteral("runtime-shutdown"), {
        {QStringLiteral("wait"), true},
    });
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    client.close();
}

void RuntimeIpcV2Test::extensionStatusJsonSerializesDestinations()
{
    ExtensionStatus status;
    status.id = QStringLiteral("org.muzaiten.ytmusic");
    status.name = QStringLiteral("YouTube Music");
    status.state = ExtensionStatus::State::Ready;
    status.destinations = {
        {QStringLiteral("home"), QStringLiteral("Home")},
        {QStringLiteral("library"), QStringLiteral("Library")},
    };

    const QJsonObject json = extensionStatusJson(status);
    QVERIFY(json.contains(QStringLiteral("destinations")));
    const QJsonArray dests = json.value(QStringLiteral("destinations")).toArray();
    QCOMPARE(dests.size(), 2);
    QCOMPARE(dests.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("home"));
    QCOMPARE(dests.at(0).toObject().value(QStringLiteral("label")).toString(), QStringLiteral("Home"));
    QCOMPARE(dests.at(1).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("library"));
    QCOMPARE(dests.at(1).toObject().value(QStringLiteral("label")).toString(), QStringLiteral("Library"));
}

QTEST_GUILESS_MAIN(RuntimeIpcV2Test)
#include "test_runtime_ipc_v2.moc"
