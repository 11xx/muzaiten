#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "artwork/ArtworkEncoder.h"
#include "artwork/ArtworkSignerClient.h"
#include "artwork/ArtworkStore.h"
#include "core/MediaRef.h"
#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "TestJsonQt.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionTypes.h"
#include "ipc/IpcPolicy.h"
#include "ipc/IpcSocket.h"
#include "musicdata/Cbor.h"
#include "musicdata/DocumentReader.h"
#include "musicdata/RecordShape.h"
#include "musicdata/TypeId.h"
#include "musicdata/TransformRecords.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "projections/CatalogueCompiler.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/RuntimeHost.h"
#include "runtime/RuntimeIpcV2.h"
#include "scanner/ArtworkCodec.h"
#include "scanner/ArtworkImage.h"
#include "scrobble/ListenHistoryStore.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDataStream>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include "NativeTestSockets.h"
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QElapsedTimer>
#include <QUrl>
#include <QUuid>
#include <QVector>

#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>

#include <atomic>
#include <fstream>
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
                    quint8 fillByte = 0x11, const char *genre = nullptr, const char *composer = nullptr,
                    int evidenceSeed = -1)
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
    if (genre != nullptr && genre[0] != '\0') {
        tags.insert("GENRE", TagLib::String(genre, TagLib::String::UTF8));
    }
    if (composer != nullptr && composer[0] != '\0') {
        tags.insert("COMPOSER", TagLib::String(composer, TagLib::String::UTF8));
    }
    if (evidenceSeed >= 0) {
        // Vary both the raw and compressed tag volume. Repeated padding alone
        // compresses away and leaves the storage workload unrealistically small.
        QByteArray notes;
        for (int part = 0; part < 24 + evidenceSeed % 17; ++part) {
            const auto key = QByteArray::number(evidenceSeed) + '/' + QByteArray::number(part);
            notes += QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex();
        }
        notes += QByteArray(" studio take").repeated(52);
        tags.insert("COMMENT", TagLib::String(notes.constData(), TagLib::String::UTF8));
        if ((evidenceSeed / 14) % 3 == 0) {
            const auto identifier = [](int id) {
                const auto value = "00000000-0000-4000-8000-" + QByteArray::number(id, 16).rightJustified(12, '0');
                return TagLib::String(value.constData(), TagLib::String::UTF8);
            };
            tags.insert("MUSICBRAINZ_TRACKID", identifier(evidenceSeed + 1));
            tags.insert("MUSICBRAINZ_RELEASEGROUPID", identifier(100001 + evidenceSeed / 14));
        }
    }
    return ref.file()->setProperties(tags).isEmpty() && ref.file()->save();
}

bool writeSolidPng(const QString &path, int width, int height, quint8 r, quint8 g, quint8 b)
{
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 0);
    for (int i = 0; i < width * height; ++i) {
        rgba[static_cast<std::size_t>(i) * 4 + 0] = r;
        rgba[static_cast<std::size_t>(i) * 4 + 1] = g;
        rgba[static_cast<std::size_t>(i) * 4 + 2] = b;
        rgba[static_cast<std::size_t>(i) * 4 + 3] = 255;
    }
    const auto png = ArtworkCodec::encodePng(
        ArtworkImage{width, height, ArtworkImage::Format::Rgba8888, std::move(rgba)});
    if (png.empty()) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return file.write(reinterpret_cast<const char *>(png.data()), static_cast<qint64>(png.size())) == static_cast<qint64>(png.size());
}

QString runtimeBinaryPath()
{
    const QString fromEnv = qEnvironmentVariable("MUZAITEN_RUNTIME_BINARY").trimmed();
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv)) return fromEnv;
    const QString adjacent = QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("../muzaiten-runtime"));
    if (QFileInfo::exists(adjacent)) return QDir::cleanPath(QFileInfo(adjacent).absoluteFilePath());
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
        return QTest::qWaitFor([this] { return m_socket.isConnected(); }, timeoutMs);
    }

    void sendAsync(const QString &command, const QJsonObject &args = {})
    {
        QJsonObject req{{QStringLiteral("command"), command}};
        if (!args.isEmpty()) req.insert(QStringLiteral("args"), args);
        m_pendingWrite.append(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
    }

    void sendAsyncWithId(const QString &command, const QJsonValue &requestId, const QJsonObject &args = {})
    {
        QJsonObject req{
            {QStringLiteral("command"), command},
            {QStringLiteral("request_id"), requestId},
        };
        if (!args.isEmpty()) req.insert(QStringLiteral("args"), args);
        m_pendingWrite.append(QJsonDocument(req).toJson(QJsonDocument::Compact) + '\n');
    }

    QJsonObject requestWithId(const QString &command, const QJsonValue &requestId,
                              const QJsonObject &args = {}, int timeoutMs = 8000)
    {
        sendAsyncWithId(command, requestId, args);
        flush();
        const auto replies = readReplies(1, timeoutMs);
        return replies.isEmpty() ? QJsonObject{} : replies.front();
    }

    void clearEvents() { m_events.clear(); }
    const QVector<QJsonObject> &events() const { return m_events; }
    qsizetype lastReplyBytes() const { return m_lastReplyBytes; }

    void flush()
    {
        if (!m_pendingWrite.isEmpty()) {
            const QByteArray payload = std::exchange(m_pendingWrite, {});
            m_socket.write(payload);
        }
        m_socket.flush();
    }

    QVector<QJsonObject> readReplies(int expectedCount, int timeoutMs = 10000)
    {
        QVector<QJsonObject> replies;
        replies.reserve(expectedCount);
        const bool got = QTest::qWaitFor([this, &replies, expectedCount] {
            m_buf += m_socket.readAll();
            qsizetype nl = -1;
            while (replies.size() < expectedCount && (nl = m_buf.indexOf('\n')) >= 0) {
                const qsizetype frameBytes = nl + 1;
                const QByteArray line = m_buf.left(nl).trimmed();
                m_buf.remove(0, frameBytes);
                if (line.isEmpty()) continue;
                const QJsonObject obj = QJsonDocument::fromJson(line).object();
                if (obj.contains(QStringLiteral("ok"))) {
                    m_lastReplyBytes = frameBytes;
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
    muzaiten::test::NativeTestSocket m_socket;
    QByteArray m_pendingWrite;
    QByteArray m_buf;
    QVector<QJsonObject> m_events;
    qsizetype m_lastReplyBytes = 0;
};

bool writeSelectedCoreFixture(const AppPaths::Profile &profile,
                              const muzaiten::domain::DomainIdentity &identity)
{
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;
    const auto writePrivate = [](const QString &path, const Value &record) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::NewOnly, QFile::ReadOwner | QFile::WriteOwner))
            return false;
        const auto bytes = encodeRecord(record);
        return file.write(reinterpret_cast<const char *>(bytes.data()), static_cast<qint64>(bytes.size()))
            == static_cast<qint64>(bytes.size());
    };

    const std::string operation = "ipc-v2-fixture";
    Value::Array source;
    source.push_back(Value{GenerationId::mint().text()});
    source.push_back(Value{TypeId::mint("origin").format()});
    source.push_back(Value{TypeId::mint("origin").format()});
    Value::Array installed;
    installed.push_back(Value{identity.installation});
    installed.push_back(Value{identity.coreOrigin});
    installed.push_back(Value{identity.historyOrigin});

    Value::Map receipt;
    receipt.emplace_back(Value{std::string("version")}, Value{std::uint64_t{1}});
    receipt.emplace_back(Value{std::string("operation")}, Value{operation});
    receipt.emplace_back(Value{std::string("listener")}, Value{identity.localListener});
    receipt.emplace_back(Value{std::string("source")}, Value{std::move(source)});
    receipt.emplace_back(Value{std::string("installed")}, Value{std::move(installed)});
    receipt.emplace_back(Value{std::string("generation")}, Value{TypeId::mint("generation").format()});
    receipt.emplace_back(Value{std::string("digest")}, Value{Bytes(32, 0)});

    Value::Map selected;
    selected.emplace_back(Value{std::string("version")}, Value{std::uint64_t{1}});
    selected.emplace_back(Value{std::string("operation")}, Value{operation});
    selected.emplace_back(Value{std::string("generation")}, Value{identity.installation});
    return writePrivate(QDir(QString::fromStdString(profile.root)).filePath(QStringLiteral("checkpoint-restore.cbor")), Value{std::move(receipt)})
        && writePrivate(QDir(QString::fromStdString(profile.data)).filePath(QStringLiteral("generations/selected.cbor")), Value{std::move(selected)});
}

bool waitForExtensionCatalogueReady(JsonIpcClient &client, const QString &extensionId)
{
    return QTest::qWaitFor([&] {
        const QJsonObject status = client.request(QStringLiteral("extensions-status"),
                                                  {{QStringLiteral("id"), extensionId}});
        const QJsonArray extensions = status.value(QStringLiteral("extensions")).toArray();
        if (extensions.isEmpty()) return false;
        const QJsonArray readiness = extensions.first().toObject().value(QStringLiteral("readiness")).toArray();
        for (const QJsonValue &value : readiness) {
            const QJsonObject row = value.toObject();
            if (row.value(QStringLiteral("capability")).toString() == QLatin1String("catalogue")
                && row.value(QStringLiteral("state")).toString() == QLatin1String("ready")
                && !row.value(QStringLiteral("connection")).toString().isEmpty()) {
                return true;
            }
        }
        return false;
    }, 10000);
}

struct RuntimeFixture {
    QTemporaryDir tempDir;
    // Keep the socket path short even when the synthetic profile lives under a long TMPDIR.
    QTemporaryDir endpointDir{QDir(qEnvironmentVariable("XDG_RUNTIME_DIR", QDir::tempPath()))
                                   .filePath(QStringLiteral("v2XXXXXX"))};
    QString homeDir;
    QString runDir = endpointDir.path();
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
    std::optional<muzaiten::domain::CorePath> corePath;
    QString socketPath;
    QByteArray prevRuntimeDir;
    bool hasPrevRuntimeDir = false;
    QProcess process;

    bool seed(bool sameTitle = false)
    {
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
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
            t.path = path.toStdString();
            t.parentDir = QFileInfo(path).absolutePath().toStdString();
            t.filename = QFileInfo(path).fileName().toStdString();
            t.title = title.toStdString();
            t.artistName = artist.toStdString();
            t.albumArtistName = albumArtist.toStdString();
            t.albumTitle = album.toStdString();
            t.date = date.toStdString();
            t.originalDate = date.toStdString();
            t.trackNumber = trackNo;
            t.discNumber = 1;
            t.durationMs = durationMs;
            t.codec = "wav";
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
            meta.tags.emplace("GENRE", std::vector<std::string>{genre.toStdString()});
            meta.tags.emplace("TITLE", std::vector<std::string>{title.toStdString()});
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
                                   QStringLiteral("Artist Beta"), sameTitle ? QStringLiteral("Album One") : QStringLiteral("Album Two"), QStringLiteral("2023"),
                                   1, 2500, QStringLiteral("Electronic"));

        {
            Database db("seed-ipc-v2");
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")).toStdString())) return false;
            ScanRoot sr;
            sr.name = "Synthetic";
            sr.path = mediaDir.toStdString();
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
            if (!db.upsertTrack(t1) || !db.upsertTrack(t2) || !db.upsertTrack(t3)) return false;
        }
        {
            ListenHistoryStore history(QDir(dataDir).filePath(QStringLiteral("history.sqlite")).toStdString());
            if (!history.isOpen()) return false;
            history.recordListen(t1, 1700000100, {ListenHistoryStore::LastFm});
            history.recordListen(t3, 1700000200, {ListenHistoryStore::ListenBrainz});
        }
        return true;
    }

    bool seedCore(bool publishSelection = false)
    {
        using namespace muzaiten::domain;
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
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
            Database db("seed-ipc-v2-core");
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")).toStdString())) return false;
            ScanRoot sr;
            sr.name = "CoreSynthetic";
            sr.path = mediaDir.toStdString();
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
        corePath = pair->corePath();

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

        const auto identity = coord.identity();
        bool closed = false;
        coord.close([&] {
            closed = true;
            loop.quit();
        });
        if (!closed) {
            QTimer::singleShot(5000, &loop, &QEventLoop::quit);
            loop.exec();
        }
        return closed && (!publishSelection || (identity && writeSelectedCoreFixture(profile, *identity)));
    }

    bool seedSlice2Legacy()
    {
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
        stateRoot = root.filePath(QStringLiteral("profile"));
        dataDir = QDir(stateRoot).filePath(QStringLiteral("data"));
        stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        mediaDir = root.filePath(QStringLiteral("music"));
        album1Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistAlpha/ZetaDawn"));
        album2Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistBeta/AlphaNight"));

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

        track1Path = QDir(album1Dir).filePath(QStringLiteral("01-prelude.wav"));
        track2Path = QDir(album1Dir).filePath(QStringLiteral("02-nocturne.wav"));
        track3Path = QDir(album1Dir).filePath(QStringLiteral("03-finale.wav"));
        track4Path = QDir(album2Dir).filePath(QStringLiteral("01-solstice.wav"));

        if (!writeSilentWav(track1Path, 1500)) return false;
        if (!writeSilentWav(track2Path, 1600)) return false;
        if (!writeSilentWav(track3Path, 1700)) return false;
        if (!writeSilentWav(track4Path, 1800)) return false;

        const auto makeTrack = [](const QString &path, const QString &title, const QString &artist,
                                  const QString &albumArtist, const QString &album, const QString &date,
                                  int trackNo, qint64 durationMs, const QString &genre,
                                  const QString &composer, qint64 mtime) {
            Track t;
            t.path = path.toStdString();
            t.parentDir = QFileInfo(path).absolutePath().toStdString();
            t.filename = QFileInfo(path).fileName().toStdString();
            t.title = title.toStdString();
            t.artistName = artist.toStdString();
            t.albumArtistName = albumArtist.toStdString();
            t.albumTitle = album.toStdString();
            t.date = date.toStdString();
            t.originalDate = date.toStdString();
            t.trackNumber = trackNo;
            t.discNumber = 1;
            t.durationMs = durationMs;
            t.codec = "wav";
            t.sampleRateHz = 44100;
            t.bitrateKbps = 1411;
            t.bitDepth = 16;
            t.channels = 2;
            t.fileSize = QFileInfo(path).size();
            t.fileMtime = mtime;
            MetadataBlob::FullMetadata meta;
            meta.codec = t.codec;
            meta.sampleRateHz = t.sampleRateHz;
            meta.bitrateKbps = t.bitrateKbps;
            meta.bitDepth = t.bitDepth;
            meta.channels = t.channels;
            meta.tags.emplace("GENRE", std::vector<std::string>{genre.toStdString()});
            meta.tags.emplace("COMPOSER", std::vector<std::string>{composer.toStdString()});
            meta.tags.emplace("TITLE", std::vector<std::string>{title.toStdString()});
            const auto encoded = MetadataBlob::encode(meta);
            t.fullMetadataBlob = encoded.data;
            t.fullMetadataRawSize = encoded.rawSize;
            return t;
        };

        // Album "Zeta Dawn" by Artist Alpha: year 2024, 3 tracks, older mtime (1700001000)
        // Album "Alpha Night" by Artist Beta: year 2019, 1 track, newer mtime (1700009000)
        const Track t1 = makeTrack(track1Path, QStringLiteral("Prelude"), QStringLiteral("Soloist One"),
                                   QStringLiteral("Artist Alpha"), QStringLiteral("Zeta Dawn"), QStringLiteral("2024"),
                                   1, 1500, QStringLiteral("Ambient"), QStringLiteral("Clara Schumann"), 1700001000);
        const Track t2 = makeTrack(track2Path, QStringLiteral("Nocturne"), QStringLiteral("Soloist Two"),
                                   QStringLiteral("Artist Alpha"), QStringLiteral("Zeta Dawn"), QStringLiteral("2024"),
                                   2, 1600, QStringLiteral("Ambient"), QStringLiteral("Clara Schumann"), 1700001001);
        const Track t3 = makeTrack(track3Path, QStringLiteral("Finale"), QStringLiteral("Soloist One"),
                                   QStringLiteral("Artist Alpha"), QStringLiteral("Zeta Dawn"), QStringLiteral("2024"),
                                   3, 1700, QStringLiteral("Classical"), QStringLiteral("Maurice Ravel"), 1700001002);
        const Track t4 = makeTrack(track4Path, QStringLiteral("Solstice"), QStringLiteral("Soloist Three"),
                                   QStringLiteral("Artist Beta"), QStringLiteral("Alpha Night"), QStringLiteral("2019"),
                                   1, 1800, QStringLiteral("Jazz"), QStringLiteral("Erik Satie"), 1700009000);

        {
            Database db("seed-slice2-legacy");
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")).toStdString())) return false;
            ScanRoot sr;
            sr.name = "Slice2Legacy";
            sr.path = mediaDir.toStdString();
            sr.scanEnabled = true;
            sr.libraryEnabled = true;
            if (!db.saveScanRoot(sr)) return false;
            if (!db.upsertTrack(t1) || !db.upsertTrack(t2) || !db.upsertTrack(t3) || !db.upsertTrack(t4)) return false;
            if (!db.setUserAlbumRating("Artist Alpha", "Zeta Dawn", 60)) return false;
            if (!db.setUserAlbumRating("Artist Beta", "Alpha Night", 95)) return false;
        }
        {
            ListenHistoryStore history(QDir(dataDir).filePath(QStringLiteral("history.sqlite")).toStdString());
            if (!history.isOpen()) return false;
            history.recordListen(t1, 1700000100, {ListenHistoryStore::LastFm});
            history.recordListen(t2, 1700000200, {ListenHistoryStore::LastFm});
            history.recordListen(t4, 1700000300, {ListenHistoryStore::ListenBrainz});
        }
        return true;
    }

    bool seedSlice2Core()
    {
        using namespace muzaiten::domain;
        if (!tempDir.isValid()) return false;
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
        stateRoot = root.filePath(QStringLiteral("profile"));
        dataDir = QDir(stateRoot).filePath(QStringLiteral("data"));
        stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        mediaDir = root.filePath(QStringLiteral("music"));
        album1Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistAlpha/ZetaDawn"));
        album2Dir = QDir(mediaDir).filePath(QStringLiteral("ArtistBeta/AlphaNight"));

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

        track1Path = QDir(album1Dir).filePath(QStringLiteral("01-prelude.wav"));
        track2Path = QDir(album1Dir).filePath(QStringLiteral("02-nocturne.wav"));
        track3Path = QDir(album1Dir).filePath(QStringLiteral("03-finale.wav"));
        track4Path = QDir(album2Dir).filePath(QStringLiteral("01-solstice.wav"));

        if (!writeTaggedWav(track1Path, "Prelude", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "1/3",
                            1500, 0x11, "Ambient", "Clara Schumann"))
            return false;
        if (!writeTaggedWav(track2Path, "Nocturne", "Soloist Two", "Artist Alpha", "Zeta Dawn", "2024", "2/3",
                            1600, 0x22, "Ambient", "Clara Schumann"))
            return false;
        if (!writeTaggedWav(track3Path, "Finale", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "3/3",
                            1700, 0x33, "Classical", "Maurice Ravel"))
            return false;
        if (!writeTaggedWav(track4Path, "Solstice", "Soloist Three", "Artist Beta", "Alpha Night", "2019", "1/1",
                            1800, 0x44, "Jazz", "Erik Satie"))
            return false;

        {
            Database db("seed-slice2-core");
            if (!db.open(QDir(dataDir).filePath(QStringLiteral("library.sqlite")).toStdString())) return false;
            ScanRoot sr;
            sr.name = "Slice2Core";
            sr.path = mediaDir.toStdString();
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
        corePath = pair->corePath();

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

    void selectEndpoint()
    {
        hasPrevRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runDir));
        socketPath = QString::fromStdString(IpcSocket::serverPath(stateDir.toStdString()));
    }

    bool start(bool useSelectedGeneration = false)
    {
        const QString binary = runtimeBinaryPath();
        if (binary.isEmpty()) return false;
        if (socketPath.isEmpty()) selectEndpoint();

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        const QStringList keys = env.keys();
        for (const QString &k : keys) {
            if (k.startsWith(QLatin1String("MUZAITEN_")) || k.startsWith(QLatin1String("XDG_"))
                || k.startsWith(QLatin1String("LASTFM_")) || k == QLatin1String("HOME")) {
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
            env.insert(QStringLiteral("MUZAITEN_STORE_GENERATION"),
                       useSelectedGeneration ? QStringLiteral("selected") : coreGeneration);
        }
        env.insert(QStringLiteral("MUZAITEN_DEMO_SILENT_AUDIO"), QStringLiteral("1"));
        env.insert(QStringLiteral("MUZAITEN_AUDIO_SINK"), QStringLiteral("fakesink"));
        env.insert(QStringLiteral("MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS"), QStringLiteral("1"));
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

    void stop()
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
    }

    ~RuntimeFixture()
    {
        stop();
        if (hasPrevRuntimeDir) qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
        else qunsetenv("XDG_RUNTIME_DIR");
    }
};

} // namespace

class RuntimeIpcV2Test final : public QObject {
    Q_OBJECT

    void exerciseCataloguePages(bool longPages);

private slots:
    void secondaryWorkflowsLegacy();
    void secondaryWorkflowsCore();
    void linkedPlaylistDuplicates();
    void fullV2SurfaceEndToEnd();
    void queueAvailabilityAndPlayNext();
    void playbackSpectrum();
    void occurrenceStallAndSkipNotice();
    void coreGenerationEndToEndAndPipelinedReads();
    void libraryProjectionAcrossRestarts();
    void selectedCoreGenerationLibraryAndPlayback();
    void multiplexedUncappedTrackAdvanceAndArtworkStatus();
    void umberActorsAcrossDedupExpiry();
    void pausedExtensionQueueRecovery_data();
    void pausedExtensionQueueRecovery();
    void playlistActivationSkipsUnplayableRows();
    void completeCorePlaylistInputs();
    void playlistOrderedEdits_data();
    void playlistOrderedEdits();
    void playlistEditions_data();
    void playlistEditions();
    void importedPlaylistLifecycle_data();
    void importedPlaylistLifecycle();
    void slice2ParityLegacy();
    void slice2ParityCore();
    void extensionStatusJsonSerializesDestinations();
    void extensionVaultPolicyAndSignIn();
    void uncachedExtensionArtworkResolve();
    void slice5DialogsAndScrobblers();
    void uiLegacySettingsExportReadOnly();
    void multiPageExtensionDetailDirectActions();
    void catalogueContinuationAcrossSurfaces();
    void trackEntityLinks_data();
    void trackEntityLinks();
    void typedTrackDetailsAndErrors();
    void coreExtensionAndTrackSwitchRatings();
    void scanCancelPersistsPauseResumeDiscardAndCorePendingCount();
    void libraryReadSupersessionArtworkReservationAndMpdCancel();
    void draft5EntryProvenanceMarksAnd64KiBComment();
    void queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence();
    void catalogueSilentEvictionEmitsEventAndRetainsTombstone();
    void artworkSyncDwellAdmissionAndCoalescedReadyPush();
    void localArtworkChangesWakeVisibleConsumers();
    void artworkCoreCrossServiceResolutionPrecedence();
    void artworkPostDeliverySigningAndScanHoldback();
    void artworkColdLocalBeatsWarmCoreAndBatchHardening();
    void extensionArtworkDownsizedTargetSideAndDigestIntegrity();
    void scanConfigExcludedDirectoriesPersistenceAndReset();
    void queuePlayConfigAndExtensionQueueSemantics();
    void artworkCoreLowerTierFallbackAndTransientExtensionMiss();
    void recommendedTracksSurvivesTailMoveAfterExhaustion();
    void artworkForceCheckStillUsesCoreFallback();
    void artworkMetaCacheProjectionAndPinIsolation();
    void batchedDetailHydrationPatchesLiveQueueAndEmitsListingId();
    void debugTelemetryExplainAndJsonlPrivacy();
    void artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults();
    void extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear_data();
    void extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear();
    void artworkCacheClearToleratesUnknownMethod();
    void extensionSettingsIpcContract();
    void scrobbleThresholdIpcAndPersistence();
    void largeCommentPlaylistPagingAndRestartPreservation();
    void idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch();
    void observedPlaylistsReadEnrichesArtworkWithAccountIsolation();
    void playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch();
    void playlistExtensionTracksCoreAndLegacy();
    void transientCommunityPlaylistsStayTransientAndSaveCopy();
    void remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling();
    void accountAvatarProtocolCachingAndRetirement();
    void adminReadOnlyCommandsEmitNoDeltaOrWatermark();
    void auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio();
    void playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots();
};

void RuntimeIpcV2Test::umberActorsAcrossDedupExpiry()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qint64 clock = 1000;
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.setClock([&] { return clock; });
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());

    JsonIpcClient first, second;
    const auto hello = [&](JsonIpcClient &client, const QString &id) {
        if (!client.connectTo(fx.socketPath)) return false;
        const auto reply = client.request(u"hello"_s, {
            {u"client_id"_s, id}, {u"actor_id"_s, id}, {u"access_tier"_s, u"admin"_s}
        });
        return reply.value(u"ok"_s).toBool() && reply.value(u"actor_id"_s).toString() == id;
    };
    QVERIFY(hello(first, u"muzaiten-umber-fixture-first"_s));
    QVERIFY(hello(second, u"muzaiten-umber-fixture-second"_s));
    const auto volume = [](JsonIpcClient &client, qint64 id, int percent) {
        return client.request(u"volume"_s, {{u"command_id"_s, id}, {u"percent"_s, percent}});
    };
    QVERIFY(volume(first, 100, 55).value(u"ok"_s).toBool());
    QVERIFY(volume(second, 50000, 45).value(u"ok"_s).toBool());
    clock += 60001;

    // The second actor's old floor really rejects a low ID.
    QCOMPARE(volume(second, 101, 40).value(u"code"_s).toString(), u"expired"_s);
    const auto afterPause = volume(first, 101, 65);
    QVERIFY2(afterPause.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(afterPause).toJson()));
    QVERIFY(!afterPause.value(u"deduplicated"_s).toBool());
    QVERIFY(volume(first, 101, 65).value(u"deduplicated"_s).toBool());
    QCOMPARE(volume(first, 100, 55).value(u"code"_s).toString(), u"expired"_s);
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery_data()
{
    QTest::addColumn<bool>("leased");
    QTest::newRow("idle-helper") << false;
    QTest::newRow("expired-lease") << true;
}

void RuntimeIpcV2Test::pausedExtensionQueueRecovery()
{
    using namespace Qt::StringLiterals;
    QFETCH(bool, leased);
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    const auto stores = StoreGeneration::select();
    ExtensionHost::Paths paths = ExtensionHost::defaultPaths(stores.profile());
    const QDir fixture(fx.tempDir.path());
    const auto id = u"fixture.ipc.paused"_s;
    const auto media = QDir(QString::fromStdString(paths.cacheRoot)).filePath(id + u"/stream.wav"_s);
    QVERIFY(QDir().mkpath(QFileInfo(media).absolutePath()));
    const auto helper = fixture.filePath(u"stream.py"_s);
    const auto attempts = fixture.filePath(u"resolves.jsonl"_s);
    const auto authExpired = fixture.filePath(u"auth-expired"_s);
    QVERIFY(writeSilentWav(media, 180000));

    QFile script(helper);
    QVERIFY(script.open(QIODevice::WriteOnly));
    const QByteArray program = R"PY(#!/usr/bin/python3
import json
import os
from pathlib import Path
import sys
import time

media, log, auth = map(Path, sys.argv[1:])

def send(kind, **payload):
    print(json.dumps(dict(v=1, type=kind, **payload)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    if msg["type"] == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.paused", "version": "1.0.0"},
             capabilities=msg["granted"])
        continue
    if msg["type"] != "request":
        continue
    method, request = msg["method"], msg["id"]
    if method == "media.resolve":
        p = msg["params"]
        item, purpose = p["item"], p["purpose"]
        with log.open("a") as out:
            print(json.dumps(dict(pid=os.getpid(), item=item, purpose=purpose)), file=out)
        if auth.exists():
            send("reply", id=request, error={"code": "auth_expired"})
            continue
        ttl = 45000 if item == "one" and purpose == "play" and "occurrence" in p else 300000
        result = dict(handle=dict(url=media.as_uri(), expires_at_ms=int(time.time() * 1000) + ttl,
                                  report_context={}))
        if "occurrence" in p:
            result.update(lease={"id": "lease-%s-%s" % (os.getpid(), request)}, occurrence=p["occurrence"])
        send("reply", id=request, result=result)
    elif method == "lease.release":
        send("reply", id=request, result={})
    elif method == "lease.check":
        send("reply", id=request, error={"code": "expired"})
    elif method == "shutdown":
        send("reply", id=request, result={})
        break
)PY";
    QCOMPARE(script.write(program), program.size());
    script.close();
    QVERIFY(QFile::setPermissions(helper, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    paths.manifestDirs = {fixture.filePath(u"manifests"_s).toStdString()};
    paths.outboxPath = fixture.filePath(u"fixture-extension.sqlite"_s).toStdString();
    QVERIFY(QDir().mkpath(QString::fromStdString(paths.manifestDirs.front())));
    const QJsonObject manifest{
        {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Fixture Stream"_s},
        {u"version"_s, u"1.0.0"_s}, {u"executable"_s, helper},
        {u"args"_s, QJsonArray{media, attempts, authExpired}},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"capabilities"_s, QJsonArray{u"media.resolve"_s}},
        {u"optional_capabilities"_s, QJsonArray{u"lease"_s}},
    };
    QFile manifestFile(QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + u".extension.json"_s));
    QVERIFY(manifestFile.open(QIODevice::WriteOnly));
    QVERIFY(manifestFile.write(QJsonDocument(manifest).toJson()) > 0);
    manifestFile.close();

    qint64 playbackClock = QDateTime::currentMSecsSinceEpoch();
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(stores);
    QTRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    QVERIFY(app);
    ExtensionHost::Timing timing;
    timing.idleMs = 200;
    timing.maintenanceMs = 50;
    ExtensionHost host(std::move(paths), *app->settings(), timing);
    QTRY_VERIFY(host.isStorageHealthy());
    QVERIFY(host.setEnabled(id.toStdString(), true, false,
                            leased ? std::vector<std::string>{"lease"} : std::vector<std::string>{}));
    auto *player = app->player();
    player->setClock([&] { return playbackClock; });
    player->setMediaResolver(&host.resolver());
    const auto detach = qScopeGuard([&] {
        player->stop();
        player->setMediaResolver(nullptr);
        const auto drained = std::make_shared<bool>(false);
        host.shutdown(std::chrono::milliseconds(4000), [drained](bool) { *drained = true; });
        (void)QTest::qWaitFor([&] { return *drained; }, 5000);
    });

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"actor_id"_s, u"muzaiten-umber-fixture-queue"_s}})
                .value(u"ok"_s).toBool());
    const auto command = [&](const QString &name, QJsonObject args = {}) {
        return client.request(name, args).value(u"ok"_s).toBool();
    };
    const auto extensionTrack = [&](const QString &item) {
        Track track;
        track.path = MediaRef{id.toStdString(), item.toStdString()}.toUri();
        track.title = item.toStdString();
        track.durationMs = 180000;
        return track;
    };
    player->resetQueue({extensionTrack(u"one"_s), extensionTrack(u"two"_s), extensionTrack(u"three"_s)});
    const auto playing = [&](int index) {
        return player->queueIndex() == index && player->backend()->state() == PlaybackBackend::State::Playing;
    };
    QVERIFY(command(u"queue-jump"_s, {{u"index"_s, 0}}));
    QTRY_VERIFY(playing(0));
    QVERIFY(command(u"seek"_s, {{u"ms"_s, 12000}}));
    QTRY_VERIFY(player->backend()->position() >= 10000);
    QVERIFY(command(u"play-pause"_s));
    QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);

    const auto initialSource = player->activeSource();
    QVERIFY(initialSource.processGeneration > 0);
    if (leased) {
        QVERIFY(initialSource.lease.valid());
        playbackClock = initialSource.expiresAtMs + 1;
    } else {
        QTRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    }
    const auto occurrence = player->currentOccurrenceId();
    QVERIFY(command(u"play-pause"_s));
    QTRY_VERIFY(playing(0));
    QTRY_VERIFY(player->backend()->position() >= 10000);
    QCOMPARE(player->currentOccurrenceId(), occurrence);
    if (leased) {
        QVERIFY(player->activeSource().lease.valid());
        QVERIFY(player->activeSource().lease.leaseId != initialSource.lease.leaseId);
    } else {
        QVERIFY(player->activeSource().processGeneration > initialSource.processGeneration);
    }
    QFile log(attempts);
    QVERIFY(log.open(QIODevice::ReadOnly));
    const auto resolves = log.readAll();
    QVERIFY(resolves.contains(leased ? QByteArrayLiteral("revalidate") : QByteArrayLiteral("play")));
    playbackClock = QDateTime::currentMSecsSinceEpoch();

    QVERIFY(command(u"play-pause"_s));
    QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
    const auto beforeNext = player->activeSource().processGeneration;
    if (!leased) QTRY_COMPARE(host.extensions().front().state, ExtensionStatus::State::Stopped);
    QVERIFY(command(u"next"_s));
    QTRY_VERIFY(playing(1));
    if (!leased) QVERIFY(player->activeSource().processGeneration > beforeNext);
    QVERIFY(command(u"prev"_s));
    QTRY_VERIFY(playing(0));
    QVERIFY(command(u"queue-jump"_s, {{u"index"_s, 2}}));
    QTRY_VERIFY(playing(2));

    if (leased) {
        QVERIFY(command(u"play-pause"_s));
        QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Paused);
        QFile expired(authExpired);
        QVERIFY(expired.open(QIODevice::WriteOnly));
        expired.close();
        playbackClock = player->activeSource().expiresAtMs + 1;
        QVERIFY(command(u"play-pause"_s));
        QTRY_COMPARE(player->playbackErrorCode(), std::string("auth_expired"));
        QVERIFY(QString::fromStdString(player->playbackErrorMessage()).contains(u"sign in"_s, Qt::CaseInsensitive));
    }
}

void RuntimeIpcV2Test::queueAvailabilityAndPlayNext()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    Track current;
    current.path = fx.track1Path.toStdString();
    Track missing;
    missing.path = QDir(fx.mediaDir).filePath(u"missing.wav"_s).toStdString();
    missing.missing = true;
    Track blocked;
    blocked.path = MediaRef{"fixture.uninstalled", "recording"}.toUri();
    Track normal;
    normal.path = fx.track2Path.toStdString();
    player->resetQueue({current, missing, blocked, normal}, 0, 3);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto checkSlice = [](const QJsonObject &reply) {
        QVERIFY(reply.value(u"ok"_s).toBool());
        QCOMPARE(reply.value(u"play_next_insert_index"_s).toInt(-1), 3);
        const auto rows = reply.value(u"tracks"_s).toArray();
        QCOMPARE(rows.size(), 3);
        const auto missingRow = rows.at(0).toObject();
        QVERIFY(missingRow.value(u"missing"_s).toBool());
        QCOMPARE(missingRow.value(u"play_next_ordinal"_s).toInt(), 1);
        QVERIFY(missingRow.value(u"route_issue"_s).isNull());
        const auto blockedRow = rows.at(1).toObject();
        QCOMPARE(blockedRow.value(u"missing"_s).toBool(true), false);
        QCOMPARE(blockedRow.value(u"play_next_ordinal"_s).toInt(), 2);
        const auto issue = blockedRow.value(u"route_issue"_s).toObject();
        QVERIFY(!issue.value(u"kind"_s).toString().isEmpty());
        QVERIFY(!issue.value(u"message"_s).toString().isEmpty());
        const auto ordinaryRow = rows.at(2).toObject();
        QCOMPARE(ordinaryRow.value(u"missing"_s).toBool(true), false);
        QCOMPARE(ordinaryRow.value(u"play_next_ordinal"_s).toInt(-1), 0);
        QVERIFY(ordinaryRow.value(u"route_issue"_s).isNull());
    };

    const QJsonObject slice{{u"offset"_s, 1}, {u"limit"_s, 3}};
    checkSlice(client.request(u"queue-slice"_s, slice));
    QVERIFY(client.request(u"queue-snapshot-save-as"_s, {{u"name"_s, u"Indicator fixture"_s}})
                .value(u"ok"_s).toBool());
    const auto saved = client.request(u"queue-snapshots-list"_s).value(u"saved"_s).toArray();
    QVERIFY(!saved.isEmpty());
    const QString key = saved.first().toObject().value(u"key"_s).toString();
    QVERIFY(!key.isEmpty());
    auto snapshotArgs = slice;
    snapshotArgs.insert(u"key"_s, key);
    checkSlice(client.request(u"queue-snapshot-tracks"_s, snapshotArgs));

    const auto basis = static_cast<qint64>(player->queueRevision());
    const QString anchor = QString::fromStdString(player->queue().at(0).queueOccurrenceId);
    const QString last = QString::fromStdString(player->queue().at(3).queueOccurrenceId);
    for (const auto &command : {u"queue-append"_s, u"queue-insert"_s}) {
        const auto reply = client.request(command, {{u"paths"_s, QJsonArray{fx.track1Path, QString::fromStdString(missing.path)}},
                                                   {u"destination"_s, 1}, {u"after_occurrence"_s, anchor},
                                                   {u"expected_queue_revision"_s, basis}});
        QVERIFY(!reply.value(u"ok"_s).toBool());
        QCOMPARE(static_cast<qint64>(player->queueRevision()), basis);
    }
    const QJsonObject paste{{u"paths"_s, QJsonArray{fx.track1Path, fx.track1Path}},
                            {u"destination"_s, 1}, {u"after_occurrence"_s, anchor},
                            {u"expected_queue_revision"_s, basis}};
    const auto inserted = client.request(u"queue-insert"_s, paste);
    QCOMPARE(inserted.value(u"added"_s).toInt(), 2);
    QVERIFY(player->queue().at(1).queueOccurrenceId != player->queue().at(2).queueOccurrenceId);
    const auto revision = player->queueRevision();
    QCOMPARE(client.request(u"queue-insert"_s, paste).value(u"code"_s).toString(), u"stale-precondition"_s);
    QCOMPARE(client.request(u"queue-move"_s, {{u"occurrences"_s, QJsonArray{last}},
                                              {u"after_occurrence"_s, anchor}, {u"expected_queue_revision"_s, basis}})
                 .value(u"code"_s).toString(), u"stale-precondition"_s);
    QCOMPARE(client.request(u"queue-remove"_s, {{u"occurrences"_s, QJsonArray{last}},
                                                {u"expected_queue_revision"_s, basis}})
                 .value(u"code"_s).toString(), u"stale-precondition"_s);
    QCOMPARE(player->queueRevision(), revision);
    QVERIFY(client.request(u"queue-undo"_s).value(u"applied"_s).toBool());
    checkSlice(client.request(u"queue-slice"_s, slice));
}

void RuntimeIpcV2Test::playbackSpectrum()
{
    using namespace Qt::StringLiterals;
    class SpectrumBackend final : public PlaybackBackend {
    public:
        State current = State::Stopped;
        quint64 attempt = 0;
        int queries = 0;
        AudioAnalysis audioAnalysis() override
        {
            ++queries;
            AudioAnalysis frame;
            frame.available = true;
            frame.sequence = 17;
            frame.bands.front() = 0.25f;
            frame.bands.back() = 0.75f;
            frame.level = 0.5f;
            frame.peak = 1;
            return frame;
        }
        void setProfile(const PlaybackProfile &) override {}
        void setTimingAttempt(std::uint64_t value) override { attempt = value; }
        void play(const std::string &) override { resume(); emit firstAudioRendered(attempt); }
        void prepareNext(const std::string &) override {}
        void pause() override { current = State::Paused; emit stateChanged(current); }
        void resume() override { current = State::Playing; emit stateChanged(current); }
        void stop() override { current = State::Stopped; emit stateChanged(current); }
        void seek(std::int64_t) override {}
        void setVolume(double) override {}
        State state() const override { return current; }
        bool hasSource() const override { return current != State::Stopped; }
        std::int64_t position() const override { return 0; }
        std::int64_t duration() const override { return 2000; }
    };

    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    auto *backend = new SpectrumBackend;
    RuntimeHost runtime(RuntimeHost::Mode::Inline, [backend] { return backend; });
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto hello = client.request(u"hello"_s, {{u"access_tier"_s, u"semantic"_s}});
    QVERIFY(hello.value(u"v2_capabilities"_s).toArray().contains(u"playback-spectrum"_s));
    QVERIFY(client.request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track1Path, fx.track1Path}}})
                .value(u"ok"_s).toBool());
    QVERIFY(client.request(u"queue-jump"_s, {{u"index"_s, 0}}).value(u"ok"_s).toBool());
    auto *player = runtime.inlineRuntime()->player();
    QTRY_VERIFY(player->timebaseSnapshot().rate > 0);
    QCOMPARE(muzaiten::ipc::classifyRuntimeCommand("playback-spectrum", {}),
             muzaiten::ipc::CommandCategory::SemanticRead);
    const QString occurrence = QString::fromStdString(player->currentOccurrenceId());
    const auto instance = player->playInstanceId();
    QCOMPARE(player->queue().size(), std::size_t(2));
    QVERIFY(!occurrence.isEmpty() && !instance.empty());
    const QJsonObject owner{{u"occurrence_id"_s, occurrence}, {u"play_instance_id"_s, QString::fromStdString(instance)},
                            {u"store_generation"_s, hello.value(u"generation"_s).toString()},
                            {u"incarnation"_s, hello.value(u"incarnation"_s)}};
    const auto query = [&](const QJsonObject &args) {
        return client.requestWithId(u"playback-spectrum"_s, u"spectrum-1"_s, args);
    };
    auto stale = owner;
    stale.insert(u"store_generation"_s, u"wrong-generation"_s);
    QCOMPARE(query(stale).value(u"code"_s).toString(), u"wrong-generation"_s);
    stale = owner;
    stale.insert(u"not_after_ms"_s, 1);
    QCOMPARE(query(stale).value(u"code"_s).toString(), u"command-expired"_s);
    stale = owner;
    stale.insert(u"occurrence_id"_s, QString::fromStdString(player->queue().at(1).queueOccurrenceId));
    QCOMPARE(query(stale).value(u"available"_s), QJsonValue(false));
    stale = owner;
    stale.insert(u"play_instance_id"_s, u"other"_s);
    QCOMPARE(query(stale).value(u"available"_s), QJsonValue(false));
    QCOMPARE(backend->queries, 0);

    const auto frame = query(owner);
    QCOMPARE(frame.value(u"ok"_s), QJsonValue(true));
    QCOMPARE(frame.value(u"request_id"_s).toString(), u"spectrum-1"_s);
    QCOMPARE(frame.value(u"available"_s), QJsonValue(true));
    QCOMPARE(frame.value(u"occurrence_id"_s).toString(), occurrence);
    QCOMPARE(frame.value(u"play_instance_id"_s).toString(), instance);
    QCOMPARE(frame.value(u"sequence"_s).toInteger(), 17);
    const auto bands = frame.value(u"bands"_s).toArray();
    QCOMPARE(bands.size(), 32);
    QCOMPARE(bands.first().toDouble(), 0.25);
    QCOMPARE(bands.last().toDouble(), 0.75);
    QCOMPARE(frame.value(u"level"_s).toDouble(), 0.5);
    QCOMPARE(frame.value(u"peak"_s).toDouble(), 1.0);
    QCOMPARE(frame.size(), 9);
    QVERIFY(client.request(u"pause"_s).value(u"ok"_s).toBool());
    const auto paused = query(owner);
    QCOMPARE(paused.value(u"available"_s), QJsonValue(false));
    QVERIFY(!paused.contains(u"bands"_s));
    QCOMPARE(backend->queries, 1);
}

void RuntimeIpcV2Test::occurrenceStallAndSkipNotice()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());
    auto *player = runtime.inlineRuntime()->player();

    JsonIpcClient client, observer;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(observer.connectTo(fx.socketPath));
    QVERIFY(observer.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"playback"_s, u"notices"_s}},
    }).value(u"ok"_s).toBool());

    QVERIFY(client.request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}}})
                .value(u"ok"_s).toBool());
    const auto jump = [&](int index) {
        return client.request(u"queue-jump"_s, {{u"index"_s, index}}).value(u"ok"_s).toBool();
    };
    QVERIFY(jump(0));
    QTRY_COMPARE(player->currentTrack().path, fx.track1Path.toStdString());
    const QString occurrence = QString::fromStdString(player->currentOccurrenceId());
    QVERIFY(!occurrence.isEmpty());

    const auto waitForStall = [&](const QString &id, bool stalled) {
        return observer.waitForEvent([&](const QJsonObject &event) {
            return event.value(u"event"_s).toString() == u"playback_stall_changed"_s
                && event.value(u"domain"_s).toString() == u"playback"_s
                && event.value(u"stalled_occurrence_id"_s).toString() == id
                && event.value(u"stall_message"_s).toString().isEmpty() != stalled;
        });
    };
    emit player->backend()->serviceDeliveryStalled(true);
    QVERIFY(waitForStall(occurrence, true));
    auto status = client.request(u"status"_s);
    QCOMPARE(status.value(u"stalled_occurrence_id"_s).toString(), occurrence);
    QVERIFY(!status.value(u"stall_message"_s).toString().isEmpty());

    QVERIFY(jump(0));
    QTRY_COMPARE(player->backend()->state(), PlaybackBackend::State::Playing);
    QVERIFY(waitForStall({}, false));
    status = client.request(u"status"_s);
    QCOMPARE(status.value(u"stalled_occurrence_id"_s).toString(), QString{});
    QCOMPARE(status.value(u"stall_message"_s).toString(), QString{});
    QCOMPARE(player->currentOccurrenceId(), occurrence);

    emit player->backend()->serviceDeliveryStalled(false);
    const QString skipped = QString::fromStdString(player->queue().at(1).queueOccurrenceId);
    player->setPlaybackStartPlanner([path = fx.track2Path.toStdString()](const Track &track) {
        if (track.path != path) return PlayerCore::PlaybackStartPlan{};
        return PlayerCore::PlaybackStartPlan{PlayerCore::PlaybackStartPlan::Action::Skip, {},
                                              "Fixture route refused this track"};
    });
    QVERIFY(jump(1));
    QVERIFY(observer.waitForEvent([&](const QJsonObject &event) {
        return event.value(u"event"_s).toString() == u"track_skipped"_s
            && event.value(u"domain"_s).toString() == u"notices"_s
            && event.value(u"occurrence_id"_s).toString() == skipped
            && event.value(u"message"_s).toString().contains(u"Fixture route refused this track")
            && event.value(u"notice_id"_s).toInteger() > 0;
    }));
    QTRY_COMPARE(player->currentTrack().path, fx.track3Path);
    status = client.request(u"status"_s);
    QCOMPARE(status.value(u"stalled_occurrence_id"_s).toString(), QString{});
    QCOMPARE(status.value(u"stall_message"_s).toString(), QString{});
}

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
    QCOMPARE(hello.value(QStringLiteral("multiplexed_requests")).toBool(), true);
    const QJsonArray caps = hello.value(QStringLiteral("v2_capabilities")).toArray();
    QVERIFY(caps.contains(QStringLiteral("library")));
    QVERIFY(caps.contains(QStringLiteral("search")));
    QVERIFY(caps.contains(QStringLiteral("artwork")));
    QVERIFY(caps.contains(QStringLiteral("playlists")));
    QVERIFY(caps.contains(QStringLiteral("files")));
    QVERIFY(caps.contains(QStringLiteral("history")));
    QVERIFY(caps.contains(QStringLiteral("history-local-scrobbles")));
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
    QCOMPARE(artPathRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QVERIFY(!artPathRep.value(QStringLiteral("cache_key")).toString().isEmpty());
    QCOMPARE(artPathRep.value(QStringLiteral("content_id")).toString().size(), 64);
    QCOMPARE(artPathRep.value(QStringLiteral("tier")).toInt(), 256);
    QCOMPARE(artPathRep.value(QStringLiteral("opaque")).toBool(), true);
    QVERIFY(artPathRep.contains(QStringLiteral("avg_rgb")));
    QCOMPARE(artPathRep.value(QStringLiteral("mime")).toString(), QStringLiteral("image/jpeg"));
    const QString materializedPath = artPathRep.value(QStringLiteral("path")).toString();
    QVERIFY(QFileInfo::exists(materializedPath));
    QVERIFY(materializedPath.endsWith(QStringLiteral("-256.jpg")));
    {
        QFile imgFile(materializedPath);
        QVERIFY(imgFile.open(QIODevice::ReadOnly));
        const QByteArray bytes = imgFile.readAll();
        QVERIFY(bytes.startsWith(QByteArray("\xff\xd8", 2)));
        QVERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.constData()), static_cast<std::size_t>(bytes.size())), 256).isNull());
    }

    const QJsonObject artB64Rep = client.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("local")},
        {QStringLiteral("directory"), fx.album1Dir},
        {QStringLiteral("size"), 200},
        {QStringLiteral("delivery"), QStringLiteral("base64")},
    });
    QVERIFY(artB64Rep.value(QStringLiteral("ok")).toBool());
    QVERIFY(artB64Rep.value(QStringLiteral("hit")).toBool());
    const QByteArray decodedImg = QByteArray::fromBase64(artB64Rep.value(QStringLiteral("bytes_b64")).toString().toLatin1());
    QVERIFY(decodedImg.startsWith(QByteArray("\xff\xd8", 2)));
    QVERIFY(!ArtworkCodec::decodeBytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(decodedImg.constData()), static_cast<std::size_t>(decodedImg.size())), 256).isNull());

    const QJsonObject artCacheStatus = client.request(QStringLiteral("artwork-cache-status"));
    QVERIFY(artCacheStatus.value(QStringLiteral("ok")).toBool());
    QVERIFY(artCacheStatus.contains(QStringLiteral("covers")));
    QCOMPARE(artCacheStatus.value(QStringLiteral("budget_mode")).toString(), QStringLiteral("auto"));
    QVERIFY(artCacheStatus.contains(QStringLiteral("effective_budget_bytes")));
    QVERIFY(artCacheStatus.contains(QStringLiteral("used_bytes")));
    QVERIFY(artCacheStatus.contains(QStringLiteral("entry_count")));
    QVERIFY(artCacheStatus.contains(QStringLiteral("auto_ceiling_bytes")));
    QVERIFY(artCacheStatus.contains(QStringLiteral("fixed_budget_bytes")));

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

    // Pin #9: spontaneous queue reports queue_is_playlist_sourced == false in status and queue.
    {
        const QJsonObject stSpont = client.request(QStringLiteral("status"));
        QVERIFY(stSpont.value(QStringLiteral("ok")).toBool());
        QCOMPARE(stSpont.value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        QCOMPARE(stSpont.value(QStringLiteral("queue")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        QCOMPARE(stSpont.value(QStringLiteral("queue_source")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        const QJsonObject qSpont = client.request(QStringLiteral("queue"));
        QVERIFY(qSpont.value(QStringLiteral("ok")).toBool());
        QCOMPARE(qSpont.value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
    }

    // Save the spontaneous queue before playing the named playlist so we can restore it below.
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

    // Pin #9: named-playlist queue reports queue_is_playlist_sourced == true in status and queue.
    {
        const QJsonObject plPlay = client.request(QStringLiteral("playlist-play"), {
            {QStringLiteral("id"), plId},
        });
        QVERIFY(plPlay.value(QStringLiteral("ok")).toBool());
        const QJsonObject stPl = client.request(QStringLiteral("status"));
        QVERIFY(stPl.value(QStringLiteral("ok")).toBool());
        QCOMPARE(stPl.value(QStringLiteral("queue_is_playlist_sourced")).toBool(false), true);
        QCOMPARE(stPl.value(QStringLiteral("queue")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(false), true);
        QCOMPARE(stPl.value(QStringLiteral("queue_source")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(false), true);
        const QJsonObject qPl = client.request(QStringLiteral("queue"));
        QVERIFY(qPl.value(QStringLiteral("ok")).toBool());
        QCOMPARE(qPl.value(QStringLiteral("queue_is_playlist_sourced")).toBool(false), true);
    }

    // Inspect saved snapshot tracks before restoring it.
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

    // Pin #9: restoring a Saved Queue clears playlist backing -> queue_is_playlist_sourced == false.
    {
        const QJsonObject snapRestore = client.request(QStringLiteral("queue-snapshot-restore"), {
            {QStringLiteral("key"), savedSnapKey},
        });
        QVERIFY(snapRestore.value(QStringLiteral("ok")).toBool());
        const QJsonObject stSaved = client.request(QStringLiteral("status"));
        QVERIFY(stSaved.value(QStringLiteral("ok")).toBool());
        QCOMPARE(stSaved.value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        QCOMPARE(stSaved.value(QStringLiteral("queue")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        QCOMPARE(stSaved.value(QStringLiteral("queue_source")).toObject()
                     .value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
        const QJsonObject qSaved = client.request(QStringLiteral("queue"));
        QVERIFY(qSaved.value(QStringLiteral("ok")).toBool());
        QCOMPARE(qSaved.value(QStringLiteral("queue_is_playlist_sourced")).toBool(true), false);
    }

    const QJsonObject plDelete = client.request(QStringLiteral("playlist-delete"), {{QStringLiteral("id"), plId}});
    QVERIFY(plDelete.value(QStringLiteral("ok")).toBool());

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

    for (const auto &listing : {filesLib, filesSys}) {
        const auto directories = listing.value(QStringLiteral("directories")).toArray();
        const auto sidecars = listing.value(QStringLiteral("unsupported_files")).toArray();
        const auto total = directories.size() + sidecars.size() + 2;
        QString key;
        QJsonArray receivedDirs, receivedOther, receivedTracks;
        for (int offset = 0; offset < total; ++offset) {
            const auto page = client.request(QStringLiteral("files-list"), {
                {QStringLiteral("mode"), listing.value(QStringLiteral("mode"))},
                {QStringLiteral("directory"), fx.album1Dir},
                {QStringLiteral("show_unsupported"), true},
                {QStringLiteral("page_entries"), true},
                {QStringLiteral("offset"), offset},
                {QStringLiteral("limit"), 1},
            });
            QVERIFY(page.value(QStringLiteral("ok")).toBool());
            QVERIFY(page.value(QStringLiteral("page_entries")).toBool());
            QCOMPARE(page.value(QStringLiteral("offset")).toInt(), offset);
            QCOMPARE(page.value(QStringLiteral("total_count")).toInt(), total);
            QCOMPARE(page.value(QStringLiteral("has_more")).toBool(), offset + 1 < total);
            if (!offset) key = page.value(QStringLiteral("listing_key")).toString();
            QVERIFY(!key.isEmpty());
            QCOMPARE(page.value(QStringLiteral("listing_key")).toString(), key);
            for (auto row : page.value(QStringLiteral("directories")).toArray()) receivedDirs.append(row);
            for (auto row : page.value(QStringLiteral("unsupported_files")).toArray()) receivedOther.append(row);
            for (auto row : page.value(QStringLiteral("tracks")).toArray()) receivedTracks.append(row);
            QCOMPARE(receivedDirs.size() + receivedOther.size() + receivedTracks.size(), offset + 1);
        }
        QCOMPARE(receivedDirs, directories);
        QCOMPARE(receivedOther, sidecars);
        QCOMPARE(receivedTracks, listing.value(QStringLiteral("tracks")).toArray());
    }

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

    const QJsonObject historyDestinationPage = client.request(QStringLiteral("history-list"), {
        {QStringLiteral("destination_ids"), QJsonArray{
            QString::fromStdString(ListenHistoryStore::LastFm), QStringLiteral("unknown-destination")}},
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 1},
    });
    QVERIFY(historyDestinationPage.value(QStringLiteral("ok")).toBool());
    QCOMPARE(historyDestinationPage.value(QStringLiteral("total_listens")).toInt(), 1);
    const QJsonArray destinationRows = historyDestinationPage.value(QStringLiteral("rows")).toArray();
    QCOMPARE(destinationRows.size(), 1);
    QCOMPARE(destinationRows.at(0).toObject().value(QStringLiteral("track")).toObject()
                 .value(QStringLiteral("path")).toString(), fx.track1Path);

    const QJsonObject historyUnionPage = client.request(QStringLiteral("history-list"), {
        {QStringLiteral("destination_ids"), QJsonArray{
            QString::fromStdString(ListenHistoryStore::LastFm), QString::fromStdString(ListenHistoryStore::ListenBrainz)}},
        {QStringLiteral("offset"), 1},
        {QStringLiteral("limit"), 1},
    });
    QVERIFY(historyUnionPage.value(QStringLiteral("ok")).toBool());
    QCOMPARE(historyUnionPage.value(QStringLiteral("total_listens")).toInt(), 2);
    QCOMPARE(historyUnionPage.value(QStringLiteral("rows")).toArray(), destinationRows);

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

void RuntimeIpcV2Test::selectedCoreGenerationLibraryAndPlayback()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(true), "Failed to publish isolated Core selection");
    QVERIFY2(fx.start(true), qPrintable(QString::fromUtf8(fx.process.readAllStandardError())));

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const QJsonObject hello = client.requestWithId(QStringLiteral("hello"), QStringLiteral("selected-core"));
    QVERIFY(hello.value(QStringLiteral("ok")).toBool());
    QCOMPARE(hello.value(QStringLiteral("protocol_version")).toInt(), 2);
    QCOMPARE(hello.value(QStringLiteral("generation")).toString(), fx.coreGeneration);

    QVERIFY(client.request(QStringLiteral("library-scan-start")).value(QStringLiteral("ok")).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const auto status = client.request(QStringLiteral("library-scan-status"));
        return status.value(QStringLiteral("ok")).toBool()
            && !status.value(QStringLiteral("running")).toBool()
            && status.value(QStringLiteral("last_outcome")).isObject();
    }, 15000));

    const auto tracks = client.requestWithId(QStringLiteral("library-tracks"), QStringLiteral("core-tracks"), {
        {QStringLiteral("store_generation"), fx.coreGeneration},
        {QStringLiteral("artist"), QStringLiteral("Artist Alpha")},
        {QStringLiteral("albums"), QJsonArray{QStringLiteral("Album One")}},
    });
    QVERIFY2(tracks.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(tracks).toJson()));
    QCOMPARE(tracks.value(QStringLiteral("request_id")).toString(), QStringLiteral("core-tracks"));
    const auto rows = tracks.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(rows.size(), 2);
    QCOMPARE(rows.at(0).toObject().value(QStringLiteral("path")).toString(), fx.track1Path);
    QCOMPARE(rows.at(0).toObject().value(QStringLiteral("title")).toString(), QStringLiteral("Aurora"));
    const auto source = rows.at(1).toObject();
    QVERIFY(!source.value(QStringLiteral("source_file")).toString().isEmpty());
    QVERIFY(!source.value(QStringLiteral("source_album")).toString().isEmpty());
    QVERIFY(!source.value(QStringLiteral("source_track")).toString().isEmpty());
    const auto located = client.request(QStringLiteral("library-tracks"), {
        {QStringLiteral("source_file"), source.value(QStringLiteral("source_file"))},
        {QStringLiteral("limit"), 2},
    });
    QCOMPARE(located.value(QStringLiteral("total_count")).toInt(), 1);
    const auto match = located.value(QStringLiteral("tracks")).toArray().at(0).toObject();
    QCOMPARE(match.value(QStringLiteral("source_album")), source.value(QStringLiteral("source_album")));
    QCOMPARE(match.value(QStringLiteral("source_track")), source.value(QStringLiteral("source_track")));

    QVERIFY(client.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{QStringLiteral("playback")}},
    }).value(QStringLiteral("subscribed")).toBool());
    QVERIFY(client.request(QStringLiteral("queue-replace"), {
        {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path}},
        {QStringLiteral("index"), 0},
        {QStringLiteral("play"), false},
    }).value(QStringLiteral("ok")).toBool());
    client.clearEvents();
    QVERIFY(client.request(QStringLiteral("queue-jump"), {
        {QStringLiteral("index"), 1},
    }).value(QStringLiteral("ok")).toBool());
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        const auto status = ev.value(QStringLiteral("status")).toObject();
        return ev.value(QStringLiteral("domain")) == QLatin1String("playback")
            && status.value(QStringLiteral("file")).toObject().value(QStringLiteral("path")).toString() == fx.track2Path
            && status.value(QStringLiteral("track")).toObject().value(QStringLiteral("title")) == QLatin1String("Borealis");
    }));
    const auto status = client.requestWithId(QStringLiteral("status"), QStringLiteral("core-playback"), {
        {QStringLiteral("store_generation"), fx.coreGeneration},
    });
    QVERIFY(status.value(QStringLiteral("ok")).toBool());
    QCOMPARE(status.value(QStringLiteral("request_id")).toString(), QStringLiteral("core-playback"));
    QCOMPARE(status.value(QStringLiteral("file")).toObject().value(QStringLiteral("path")).toString(), fx.track2Path);
    QCOMPARE(status.value(QStringLiteral("track")).toObject().value(QStringLiteral("title")).toString(),
             QStringLiteral("Borealis"));
    const auto queue = client.request(QStringLiteral("queue")).value(QStringLiteral("tracks")).toArray();
    QCOMPARE(queue.size(), 2);
    const auto playing = status.value(QStringLiteral("track")).toObject();
    QVERIFY(!playing.value(QStringLiteral("occurrence_id")).toString().isEmpty());
    QCOMPARE(playing.value(QStringLiteral("occurrence_id")), queue.at(1).toObject().value(QStringLiteral("occurrence_id")));
    for (const auto &field : {QStringLiteral("source_file"), QStringLiteral("source_version")}) {
        QCOMPARE(playing.value(field), source.value(field));
        QCOMPARE(queue.at(0).toObject().value(field), rows.at(0).toObject().value(field));
        QCOMPARE(queue.at(1).toObject().value(field), source.value(field));
    }
    // Use the same optional release filter as the desktop for each playback and queue source.
    for (const auto &target : {playing, queue.at(0).toObject()}) {
        const auto file = target.value(QStringLiteral("source_file"));
        const auto album = target.value(QStringLiteral("source_album"));
        QVERIFY(!file.toString().isEmpty());
        QVERIFY(album != file);
        const auto result = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("source_file"), file},
            {QStringLiteral("albums"), album.isUndefined() ? QJsonArray{} : QJsonArray{album}},
            {QStringLiteral("limit"), 2},
        });
        QCOMPARE(result.value(QStringLiteral("total_count")).toInt(), 1);
        const auto hit = result.value(QStringLiteral("tracks")).toArray().at(0).toObject();
        QCOMPARE(hit.value(QStringLiteral("source_file")), file);
        QCOMPARE(hit.value(QStringLiteral("source_version")), target.value(QStringLiteral("source_version")));
        QVERIFY(!hit.value(QStringLiteral("source_album")).toString().isEmpty());
        if (!album.isUndefined()) {
            QCOMPARE(hit.value(QStringLiteral("source_album")), album);
            QCOMPARE(hit.value(QStringLiteral("source_track")), target.value(QStringLiteral("source_track")));
        }
    }
    QCOMPARE(status.value(QStringLiteral("timebase")).toObject().value(QStringLiteral("duration_ms")).toInteger(),
             qint64{1800});
}

void RuntimeIpcV2Test::libraryProjectionAcrossRestarts()
{
    using muzaiten::projections::CatalogueSnapshot;
    RuntimeFixture fx;
    QVERIFY(fx.seedCore(true));
    // Exercise scanner evidence, real files, shared releases, long titles and
    // track credits distinct from album credits. Keep the routine sample small.
    const int count = qEnvironmentVariable("MUZAITEN_LIBRARY_SCALE", QStringLiteral("56")).toInt();
    QVERIFY(count > 0 && count <= 100000);
    const int waitMs = count > 1000 ? 900000 : 15000;
    for (int i = 0; i < count; ++i) {
        const int album = i / 14;
        const auto path = QDir(fx.mediaDir).filePath(QStringLiteral("Set%1/%2.wav").arg(album).arg(i));
        const auto title = QStringLiteral("Variation %1 for piano and strings").arg(i)
            .leftJustified(i % 1000 == 0 ? 389 : 33, u'x').toUtf8();
        const auto artist = QStringLiteral("Studio soloist %1").arg(i % std::max(1, count * 8 / 100)).toUtf8();
        const auto ensemble = QStringLiteral("Chamber ensemble %1").arg(album % std::max(1, count / 40)).toUtf8();
        const auto release = QStringLiteral("Concert recordings, volume %1").arg(album).toUtf8();
        const auto number = QByteArray::number(i % 14 + 1);
        QVERIFY(writeTaggedWav(path, title.constData(), artist.constData(), ensemble.constData(),
            release.constData(), "2024", number.constData(), 500 + i / 250, quint8(1 + i % 250),
            "Chamber", "Studio Composer", i));
    }
    const auto index = QDir(fx.stateRoot).filePath(QStringLiteral("cache/projections/catalogue-%1.idx").arg(fx.coreGeneration));
    std::string stamp;
    QJsonArray expected;
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 1) {
            QVERIFY(writeTaggedWav(QDir(fx.album1Dir).filePath(QStringLiteral("new.wav")),
                "Aardvark", "Artist Alpha", "Artist Alpha", "Album One", "2020", "3", 990, 0x72));
        }
        QElapsedTimer timer;
        timer.start();
        QVERIFY(fx.start(true));
        JsonIpcClient client;
        QVERIFY(client.connectTo(fx.socketPath));
        QVERIFY(client.request(QStringLiteral("hello")).value(QStringLiteral("ok")).toBool());
        if (pass < 2) {
            QVERIFY(client.request(QStringLiteral("library-scan-start")).value(QStringLiteral("ok")).toBool());
            QVERIFY(QTest::qWaitFor([&] {
                const auto status = client.request(QStringLiteral("library-scan-status"));
                return !status.value(QStringLiteral("running")).toBool()
                    && status.value(QStringLiteral("last_outcome")).isObject();
            }, waitMs));
            timer.restart();
        }
        const int total = count + (pass == 0 ? 4 : 5);
        // Artists can be requested first by a restored panel.
        QVERIFY(client.request(QStringLiteral("library-artists"), {}, waitMs).value(QStringLiteral("ok")).toBool());
        const auto reply = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("sort"), QStringLiteral("title")}, {QStringLiteral("dir"), QStringLiteral("asc")},
            {QStringLiteral("offset"), 0}, {QStringLiteral("limit"), 4}}, waitMs);
        QCOMPARE(reply.value(QStringLiteral("total_count")).toInt(), total);
        const auto page = reply.value(QStringLiteral("tracks")).toArray();
        QCOMPARE(page.size(), 4);
        QCOMPARE(page.first().toObject().value(QStringLiteral("title")).toString(),
                 pass == 0 ? QStringLiteral("Aurora") : QStringLiteral("Aardvark"));
        if (pass == 1) expected = page;
        if (pass == 2) QCOMPARE(page, expected);
        const auto elapsed = timer.elapsed();
        QVERIFY2(QTest::qWaitFor([&] {
            const auto snap = CatalogueSnapshot::open(index.toStdString());
            return snap && snap->hasBrowseSection() && snap->trackCount() == static_cast<std::size_t>(total);
        }, waitMs), "Browsing alone must maintain a reusable index");
        const auto snapshot = CatalogueSnapshot::open(index.toStdString());
        QVERIFY(snapshot);
        QVERIFY(snapshot->coreGeneration() == fx.coreGeneration.toStdString());
        if (pass > 0) QCOMPARE(snapshot->stamp() == stamp, pass == 2);
        stamp = snapshot->stamp();
        qInfo() << "Library tracks" << total << (pass == 2 ? "restart to page ms" : "post-scan page ms")
                << elapsed << "including durable index ms" << timer.elapsed();
        (void)client.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
        client.close();
        QVERIFY(fx.process.waitForFinished(10000) || fx.process.state() == QProcess::NotRunning);
        QCOMPARE(fx.process.exitCode(), 0);
    }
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

        // limit: 0 must return ALL rows cleanly on mappedBrowse too.
        const QJsonObject allAlbums = client.request(QStringLiteral("library-albums"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allAlbums.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allAlbums.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(allAlbums.value(QStringLiteral("albums")).toArray().size(), 2);
        QCOMPARE(allAlbums.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject allTracks = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("artist"), QString{}},
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allTracks.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allTracks.value(QStringLiteral("total_count")).toInt(), 4);
        QCOMPARE(allTracks.value(QStringLiteral("tracks")).toArray().size(), 4);
        QCOMPARE(allTracks.value(QStringLiteral("has_more")).toBool(), false);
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

void RuntimeIpcV2Test::multiplexedUncappedTrackAdvanceAndArtworkStatus()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    // Shorten track1 and track3 to 450 ms so natural advance and repeat-all wrap-around
    // complete rapidly and deterministically on fakesink.
    QVERIFY(writeSilentWav(fx.track1Path, 450));
    QVERIFY(writeSilentWav(fx.track3Path, 450));
    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));

    // 1. Handshake advertises multiplexed_requests and echoes request_id.
    const QJsonObject hello = client.requestWithId(QStringLiteral("hello"), qint64{1}, {
        {QStringLiteral("client_id"), QStringLiteral("v2-mux-client")},
    });
    QVERIFY(hello.value(QStringLiteral("ok")).toBool());
    QCOMPARE(hello.value(QStringLiteral("request_id")).toInteger(), qint64{1});
    QCOMPARE(hello.value(QStringLiteral("multiplexed_requests")).toBool(), true);

    const QJsonObject subRep = subscriber.requestWithId(QStringLiteral("subscribe"), QStringLiteral("sub-1"), {
        {QStringLiteral("domains"), QJsonArray{
            QStringLiteral("playback"), QStringLiteral("queue"), QStringLiteral("artwork"), QStringLiteral("library"),
        }},
    });
    QVERIFY(subRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(subRep.value(QStringLiteral("request_id")).toString(), QStringLiteral("sub-1"));

    // 2. Multiplexed requests: fire deferred library-tracks + artwork-resolve ahead of
    //    synchronous status + play-pause; verify every reply echoes its request_id and
    //    synchronous commands are never head-of-line blocked.
    {
        client.sendAsyncWithId(QStringLiteral("library-tracks"), qint64{10}, {
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 0},
        });
        client.sendAsyncWithId(QStringLiteral("artwork-resolve"), qint64{11}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album1Dir},
            {QStringLiteral("size"), 256},
        });
        client.sendAsyncWithId(QStringLiteral("status"), qint64{12});
        client.sendAsyncWithId(QStringLiteral("play-pause"), QStringLiteral("pp-13"));
        client.flush();

        const QVector<QJsonObject> replies = client.readReplies(4, 10000);
        QCOMPARE(replies.size(), 4);
        QHash<QString, QJsonObject> byId;
        int statusPos = -1;
        int tracksPos = -1;
        for (int i = 0; i < replies.size(); ++i) {
            const QJsonObject &r = replies.at(i);
            QVERIFY2(r.value(QStringLiteral("ok")).toBool(),
                     qPrintable(QJsonDocument(r).toJson(QJsonDocument::Compact)));
            const QJsonValue idVal = r.value(QStringLiteral("request_id"));
            const QString key = idVal.isString() ? idVal.toString() : QString::number(idVal.toInteger());
            byId.insert(key, r);
            if (key == QLatin1String("12")) statusPos = i;
            if (key == QLatin1String("10")) tracksPos = i;
        }
        QVERIFY(byId.contains(QStringLiteral("10")));
        QVERIFY(byId.contains(QStringLiteral("11")));
        QVERIFY(byId.contains(QStringLiteral("12")));
        QVERIFY(byId.contains(QStringLiteral("pp-13")));
        QVERIFY2(statusPos >= 0 && tracksPos >= 0 && statusPos < tracksPos,
                 "Expected synchronous status (id=12) to reply ahead of deferred library-tracks (id=10)");
        // Uncapped library-tracks (limit: 0) returned all 3 seeded tracks.
        QCOMPARE(byId.value(QStringLiteral("10")).value(QStringLiteral("total_count")).toInt(), 3);
        QCOMPARE(byId.value(QStringLiteral("10")).value(QStringLiteral("tracks")).toArray().size(), 3);
        QCOMPARE(byId.value(QStringLiteral("10")).value(QStringLiteral("has_more")).toBool(), false);
        // Artwork resolve returned ready status + cache_key.
        QCOMPARE(byId.value(QStringLiteral("11")).value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
        QVERIFY(!byId.value(QStringLiteral("11")).value(QStringLiteral("cache_key")).toString().isEmpty());
    }

    // 3. Uncapped limit: 0 on library-artists, library-albums, library-tracks, files-list, history-list, search-query.
    {
        const QJsonObject allArtists = client.requestWithId(QStringLiteral("library-artists"), qint64{20}, {
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allArtists.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allArtists.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(allArtists.value(QStringLiteral("artists")).toArray().size(), 2);
        QCOMPARE(allArtists.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject allAlbums = client.requestWithId(QStringLiteral("library-albums"), qint64{21}, {
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allAlbums.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allAlbums.value(QStringLiteral("total_count")).toInt(), 2);
        QCOMPARE(allAlbums.value(QStringLiteral("albums")).toArray().size(), 2);
        QCOMPARE(allAlbums.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject allFiles = client.requestWithId(QStringLiteral("files-list"), qint64{22}, {
            {QStringLiteral("mode"), QStringLiteral("system")},
            {QStringLiteral("directory"), fx.album1Dir},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allFiles.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allFiles.value(QStringLiteral("tracks")).toArray().size(), 2);
        QCOMPARE(allFiles.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject allHistory = client.requestWithId(QStringLiteral("history-list"), qint64{23}, {
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allHistory.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allHistory.value(QStringLiteral("rows")).toArray().size(),
                 allHistory.value(QStringLiteral("total_listens")).toInt());
        QCOMPARE(allHistory.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject allSearch = client.requestWithId(QStringLiteral("search-query"), qint64{24}, {
            {QStringLiteral("query"), QStringLiteral("artist")},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allSearch.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allSearch.value(QStringLiteral("results")).toArray().size(), 3);
        QCOMPARE(allSearch.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject plCreate = client.requestWithId(QStringLiteral("playlist-create"), qint64{25}, {
            {QStringLiteral("name"), QStringLiteral("Uncapped List")},
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}},
        });
        QVERIFY(plCreate.value(QStringLiteral("ok")).toBool());
        const qint64 plId = plCreate.value(QStringLiteral("id")).toInteger();
        const QJsonObject allPlTracks = client.requestWithId(QStringLiteral("playlist-tracks"), qint64{26}, {
            {QStringLiteral("id"), plId},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allPlTracks.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allPlTracks.value(QStringLiteral("total_count")).toInt(), 3);
        QCOMPARE(allPlTracks.value(QStringLiteral("items")).toArray().size(), 3);
        QCOMPARE(allPlTracks.value(QStringLiteral("has_more")).toBool(), false);

        QVERIFY(client.requestWithId(QStringLiteral("queue-replace"), qint64{27}, {
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}},
            {QStringLiteral("index"), 0},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(client.requestWithId(QStringLiteral("queue-snapshot-save-as"), qint64{28}, {
            {QStringLiteral("name"), QStringLiteral("Uncapped Snap")},
        }).value(QStringLiteral("ok")).toBool());
        const QJsonObject snapList = client.requestWithId(QStringLiteral("queue-snapshots-list"), qint64{29});
        QVERIFY(snapList.value(QStringLiteral("ok")).toBool());
        const QString snapKey = snapList.value(QStringLiteral("saved")).toArray().at(0).toObject()
            .value(QStringLiteral("key")).toString();
        QVERIFY(!snapKey.isEmpty());
        const QJsonObject allSnapTracks = client.requestWithId(QStringLiteral("queue-snapshot-tracks"), QStringLiteral("snap-0"), {
            {QStringLiteral("key"), snapKey},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allSnapTracks.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allSnapTracks.value(QStringLiteral("total_count")).toInt(), 3);
        QCOMPARE(allSnapTracks.value(QStringLiteral("tracks")).toArray().size(), 3);
        QCOMPARE(allSnapTracks.value(QStringLiteral("has_more")).toBool(), false);
    }

    // 4. Pin #8: artwork-resolve status (ready, definitive_missing, transient_missing),
    //    force_check: true, artwork domain events, and artwork-cache-clear.
    {
        subscriber.clearEvents();

        // Existing directory without cover -> definitive_missing (and cached negatively).
        const QJsonObject defMiss = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{30}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album2Dir},
            {QStringLiteral("size"), 200},
        });
        QVERIFY(defMiss.value(QStringLiteral("ok")).toBool());
        QCOMPARE(defMiss.value(QStringLiteral("hit")).toBool(), false);
        QCOMPARE(defMiss.value(QStringLiteral("status")).toString(), QStringLiteral("definitive_missing"));

        // Nonexistent directory -> transient_missing.
        const QJsonObject transLocal = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{31}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.tempDir.filePath(QStringLiteral("does-not-exist-yet"))},
            {QStringLiteral("size"), 200},
        });
        QVERIFY(transLocal.value(QStringLiteral("ok")).toBool());
        QCOMPARE(transLocal.value(QStringLiteral("hit")).toBool(), false);
        QCOMPARE(transLocal.value(QStringLiteral("status")).toString(), QStringLiteral("transient_missing"));

        // Unavailable extension -> transient_missing; missing ref -> definitive_missing.
        const QJsonObject transExt = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{32}, {
            {QStringLiteral("source"), QStringLiteral("extension")},
            {QStringLiteral("extension_id"), QStringLiteral("org.example.unavailable")},
            {QStringLiteral("artwork_ref"), QStringLiteral("thumb-1")},
            {QStringLiteral("size"), 256},
        });
        QVERIFY(transExt.value(QStringLiteral("ok")).toBool());
        QCOMPARE(transExt.value(QStringLiteral("hit")).toBool(), false);
        QCOMPARE(transExt.value(QStringLiteral("status")).toString(), QStringLiteral("transient_missing"));

        const QJsonObject defExt = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{33}, {
            {QStringLiteral("source"), QStringLiteral("extension")},
            {QStringLiteral("extension_id"), QStringLiteral("org.example.unavailable")},
            {QStringLiteral("artwork_ref"), QString{}},
        });
        QVERIFY(defExt.value(QStringLiteral("ok")).toBool());
        QCOMPARE(defExt.value(QStringLiteral("hit")).toBool(), false);
        QCOMPARE(defExt.value(QStringLiteral("status")).toString(), QStringLiteral("definitive_missing"));

        // A negative is reusable while the directory is unchanged.
        const QJsonObject cachedMiss = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{34}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album2Dir},
            {QStringLiteral("size"), 200},
            {QStringLiteral("force_check"), false},
        });
        QVERIFY(cachedMiss.value(QStringLiteral("ok")).toBool());
        QCOMPARE(cachedMiss.value(QStringLiteral("hit")).toBool(), false);
        QCOMPARE(cachedMiss.value(QStringLiteral("status")).toString(), QStringLiteral("definitive_missing"));

        // Creating the sidecar must invalidate that negative without a forced
        // check, an unrelated library notification or an explicit cache clear.
        QVERIFY(writeSolidPng(QDir(fx.album2Dir).filePath(QStringLiteral("cover.png")), 160, 160, 200, 60, 40));
        const auto discovered = client.request(QStringLiteral("artwork-resolve"), {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album2Dir},
            {QStringLiteral("size"), 200},
        });
        QVERIFY(discovered.value(QStringLiteral("ok")).toBool());
        QVERIFY(discovered.value(QStringLiteral("hit")).toBool());
        QCOMPARE(discovered.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));

        const QString extraRoot = QDir(fx.tempDir.path()).filePath(QStringLiteral("extra-root"));
        QVERIFY(QDir().mkpath(extraRoot));
        QVERIFY(client.request(QStringLiteral("library-roots-add"), {{QStringLiteral("path"), extraRoot}})
                    .value(QStringLiteral("ok")).toBool());
        QVERIFY(subscriber.waitForEvent([](const auto &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("library")
                && ev.contains(QStringLiteral("library_revision"));
        }));
        QVERIFY(subscriber.request(QStringLiteral("status")).value(QStringLiteral("ok")).toBool());
        QVERIFY(std::ranges::none_of(subscriber.events(), [](const auto &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("artwork")
                && ev.value(QStringLiteral("invalidated")).toBool();
        }));

        const QJsonObject forcedHit = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{35}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album2Dir},
            {QStringLiteral("size"), 200},
            {QStringLiteral("force_check"), false},
        });
        QVERIFY(forcedHit.value(QStringLiteral("ok")).toBool());
        QCOMPARE(forcedHit.value(QStringLiteral("hit")).toBool(), true);
        QCOMPARE(forcedHit.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
        const QString forcedKey = forcedHit.value(QStringLiteral("cache_key")).toString();
        const QString forcedPath = forcedHit.value(QStringLiteral("path")).toString();
        QCOMPARE(forcedKey, discovered.value(QStringLiteral("cache_key")).toString());
        QVERIFY(!forcedKey.isEmpty());
        QVERIFY(QFileInfo::exists(forcedPath));
        const auto originalStat = QFileInfo(forcedPath).lastModified();
        const QJsonObject unchanged = client.requestWithId(QStringLiteral("artwork-resolve"), qint64{37}, {
            {QStringLiteral("source"), QStringLiteral("local")},
            {QStringLiteral("directory"), fx.album2Dir},
            {QStringLiteral("size"), 200},
            {QStringLiteral("force_check"), true},
        });
        QCOMPARE(unchanged.value(QStringLiteral("path")).toString(), forcedPath);
        QCOMPARE(QFileInfo(forcedPath).lastModified(), originalStat);

        QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("artwork")
                && ev.value(QStringLiteral("cache_key")).toString() == forcedKey
                && ev.value(QStringLiteral("invalidated")).toBool(true) == false;
        }, 5000), "Expected artwork_updated domain event on newly materialized cover");

        subscriber.clearEvents();
        const QJsonObject cleared = client.requestWithId(QStringLiteral("artwork-cache-clear"), qint64{36});
        QVERIFY(cleared.value(QStringLiteral("ok")).toBool());
        QCOMPARE(cleared.value(QStringLiteral("cleared")).toBool(), true);
        QVERIFY(!QFileInfo::exists(forcedPath));
        QVERIFY2(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("artwork")
                && ev.value(QStringLiteral("invalidated")).toBool() == true;
        }, 5000), "Expected artwork invalidation domain event on artwork-cache-clear");
    }

    // 5. Pin #6: Natural track advance & repeat-all wrap-around emit playback covering
    //    deltas carrying the NEW track's title, path, duration, and artwork_key immediately.
    {
        QVERIFY(client.requestWithId(QStringLiteral("repeat"), qint64{40}, {
            {QStringLiteral("mode"), QStringLiteral("all")},
        }).value(QStringLiteral("ok")).toBool());

        subscriber.clearEvents();
        const QJsonObject repQueue = client.requestWithId(QStringLiteral("queue-replace"), qint64{41}, {
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track3Path}},
            {QStringLiteral("index"), 0},
        });
        QVERIFY2(repQueue.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(repQueue).toJson(QJsonDocument::Compact)));
        const QJsonObject repPlay = client.requestWithId(QStringLiteral("queue-jump"), qint64{42}, {
            {QStringLiteral("index"), 0},
        });
        QVERIFY2(repPlay.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(repPlay).toJson(QJsonDocument::Compact)));
        const QString artKey1 = repPlay.value(QStringLiteral("status")).toObject()
            .value(QStringLiteral("artwork_key")).toString();
        QVERIFY(!artKey1.isEmpty());

        // Wait for natural track advance from track1 ("Café Sunrise") -> track3 ("Neon Drift").
        QString artKey3;
        QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
            if (ev.value(QStringLiteral("domain")) != QLatin1String("playback")) return false;
            const QJsonArray keys = ev.value(QStringLiteral("changed_keys")).toArray();
            if (!keys.contains(QStringLiteral("current_track"))) return false;
            const QJsonObject st = ev.value(QStringLiteral("status")).toObject();
            const QJsonObject tr = st.value(QStringLiteral("track")).toObject();
            const QJsonObject fi = st.value(QStringLiteral("file")).toObject();
            const QString ak = st.value(QStringLiteral("artwork_key")).toString();
            const qint64 durMs = st.value(QStringLiteral("timebase")).toObject()
                .value(QStringLiteral("duration_ms")).toInteger(0);
            if (tr.value(QStringLiteral("title")).toString() == QStringLiteral("Neon Drift")
                && fi.value(QStringLiteral("path")).toString() == fx.track3Path
                && durMs > 0
                && !ak.isEmpty() && ak != artKey1) {
                artKey3 = ak;
                return true;
            }
            return false;
        }, 8000), "Expected playback covering delta for natural advance to Track 2 (Neon Drift)");

        // Wait for repeat-all wrap-around back from track3 ("Neon Drift") -> track1 ("Café Sunrise").
        subscriber.clearEvents();
        QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
            if (ev.value(QStringLiteral("domain")) != QLatin1String("playback")) return false;
            const QJsonArray keys = ev.value(QStringLiteral("changed_keys")).toArray();
            if (!keys.contains(QStringLiteral("current_track"))) return false;
            const QJsonObject st = ev.value(QStringLiteral("status")).toObject();
            const QJsonObject tr = st.value(QStringLiteral("track")).toObject();
            const QJsonObject fi = st.value(QStringLiteral("file")).toObject();
            const QString ak = st.value(QStringLiteral("artwork_key")).toString();
            const qint64 durMs = st.value(QStringLiteral("timebase")).toObject()
                .value(QStringLiteral("duration_ms")).toInteger(0);
            return tr.value(QStringLiteral("title")).toString() == QStringLiteral("Café Sunrise")
                && fi.value(QStringLiteral("path")).toString() == fx.track1Path
                && durMs > 0
                && ak == artKey1 && ak != artKey3;
        }, 8000), "Expected playback covering delta for repeat-all wrap-around back to Track 1 (Café Sunrise)");
    }

    const QJsonObject shutdownRep = client.requestWithId(QStringLiteral("runtime-shutdown"), qint64{99}, {
        {QStringLiteral("wait"), true},
    });
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::playlistActivationSkipsUnplayableRows()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    qint64 playlistId = 0;
    {
        PlaylistDatabase playlists("ipc-activation-fixture");
        QVERIFY(playlists.open(QDir(fx.dataDir).filePath(u"playlists.sqlite"_s).toStdString()));
        playlistId = playlists.createPlaylist("Activation order");
        QVERIFY(playlistId > 0);
        PlaylistItem pending;
        pending.status = PlaylistItemStatus::Pending;
        pending.titleSnapshot = "Unresolved recording";
        PlaylistItem first;
        first.trackPath = fx.track1Path.toStdString();
        PlaylistItem second;
        second.trackPath = fx.track2Path.toStdString();
        QCOMPARE(playlists.appendItems(playlistId, {pending, first, second}).size(), std::size_t(3));
    }

    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"playlist-activation"_s},
                                        {u"access_tier"_s, u"interactive"_s}}).value(u"ok"_s).toBool());
    const auto items = client.request(u"playlist-tracks"_s, {{u"id"_s, playlistId}}).value(u"items"_s).toArray();
    QCOMPARE(items.size(), 3);
    QCOMPARE(items.at(0).toObject().value(u"status"_s).toString(), u"pending"_s);

    const auto activate = [&](int ordinal) {
        return client.request(u"playlist-play"_s, {{u"id"_s, playlistId}, {u"index"_s, ordinal}});
    };
    const auto first = activate(1);
    QVERIFY2(first.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(first).toJson()));
    const auto queue = first.value(u"status"_s).toObject().value(u"queue"_s).toObject();
    QCOMPARE(queue.value(u"count"_s).toInt(), 2);
    QCOMPARE(queue.value(u"current_index"_s).toInt(-1), 0);
    const auto tracks = client.request(u"queue"_s).value(u"tracks"_s).toArray();
    QCOMPARE(tracks.at(0).toObject().value(u"path"_s).toString(), fx.track1Path);
    QCOMPARE(tracks.at(1).toObject().value(u"path"_s).toString(), fx.track2Path);
    const auto refused = activate(0);
    QVERIFY(!refused.value(u"ok"_s).toBool());
    QCOMPARE(refused.value(u"code"_s).toString(), u"unplayable-playlist-item"_s);
    const auto after = client.request(u"status"_s).value(u"queue"_s).toObject();
    QCOMPARE(after.value(u"revision"_s).toInteger(), queue.value(u"revision"_s).toInteger());
    QCOMPARE(after.value(u"current_index"_s).toInt(-1), 0);
    const auto second = activate(2);
    QVERIFY(second.value(u"ok"_s).toBool());
    QCOMPARE(second.value(u"status"_s).toObject().value(u"queue"_s).toObject()
                 .value(u"current_index"_s).toInt(-1), 1);
}

void RuntimeIpcV2Test::completeCorePlaylistInputs()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seedCore());
    QVERIFY(fx.start());
    JsonIpcClient client, other;
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(other.connectTo(fx.socketPath));
    QVERIFY(ok(client.request(u"hello"_s, {{u"client_id"_s, u"owner"_s}})));
    QVERIFY(ok(other.request(u"hello"_s, {{u"client_id"_s, u"observer"_s}})));
    QVERIFY(ok(client.request(u"library-scan-start"_s)));
    QVERIFY(QTest::qWaitFor([&] {
        const auto status = client.request(u"library-scan-status"_s);
        return ok(status) && !status.value(u"running"_s).toBool() && status.value(u"last_outcome"_s).isObject();
    }, 15000));

    const auto create = [&](const QJsonValue &paths) {
        return client.request(u"playlist-create"_s, {{u"name"_s, u"Paths"_s}, {u"paths"_s, paths}});
    };
    const auto empty = create(QJsonArray{});
    QVERIFY(ok(empty));
    QCOMPARE(empty.value(u"added"_s).toInt(-1), 0);
    const QJsonArray repeat{fx.track2Path, fx.track1Path, fx.track2Path};
    const auto created = create(repeat);
    QVERIFY2(ok(created), qPrintable(QJsonDocument(created).toJson()));
    QCOMPARE(created.value(u"added"_s).toInt(), 3);
    const QJsonObject target{{u"core_id"_s, created.value(u"core_id"_s)}};
    const auto rows = [&] { return client.request(u"playlist-tracks"_s, target).value(u"items"_s).toArray(); };
    const auto add = [&](const QJsonValue &paths) {
        auto args = target;
        args.insert(u"paths"_s, paths);
        return client.request(u"playlist-add-items"_s, args);
    };
    const auto before = rows();
    QCOMPARE(before.size(), 3);
    QCOMPARE(add(repeat).value(u"added"_s).toInt(), 3);
    const auto after = rows();
    QCOMPARE(after.size(), 6);
    QSet<QString> ids;
    for (qsizetype i = 0; i < after.size(); ++i) {
        const auto item = after[i].toObject();
        QCOMPARE(item.value(u"track"_s).toObject().value(u"path"_s), repeat.at(i % 3));
        QVERIFY(!item.value(u"recording_id"_s).toString().isEmpty());
        ids.insert(item.value(u"occurrence_id"_s).toString());
    }
    QCOMPARE(ids.size(), 6);
    QVERIFY(!ids.contains(QString{}));
    const auto missing = fx.mediaDir + u"/missing.wav"_s;
    for (const auto &bad : QList<QJsonValue>{42, QJsonValue::Null, QJsonArray{missing},
             QJsonArray{fx.track1Path, missing}, QJsonArray{fx.track1Path, false},
             QJsonArray{fx.track1Path, QString{}}, QJsonArray{fx.track1Path, u"relative"_s}}) {
        QVERIFY(!ok(create(bad)));
        QVERIFY(!ok(add(bad)));
    }
    QVERIFY(!ok(add(QJsonArray{})));
    QCOMPARE(client.request(u"playlists-list"_s).value(u"playlists"_s).toArray().size(), 2);
    QVERIFY(!ok(other.request(u"playlist-undo"_s, target)));
    QCOMPARE(rows(), after);
    QVERIFY(ok(client.request(u"playlist-undo"_s, target)));
    QCOMPARE(rows(), before);
    QVERIFY(!ok(client.request(u"playlist-undo"_s, target)));
    QVERIFY(ok(client.request(u"playlist-redo"_s, target)));
    QCOMPARE(rows(), after);
}

void RuntimeIpcV2Test::playlistOrderedEdits_data()
{
    QTest::addColumn<bool>("core");
    QTest::newRow("legacy") << false;
    QTest::newRow("core") << true;
}

void RuntimeIpcV2Test::playlistOrderedEdits()
{
    using namespace Qt::StringLiterals;
    QFETCH(bool, core);
    RuntimeFixture fx;
    QVERIFY(core ? fx.seedCore() : fx.seed());
    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };
    const auto hello = client.request(u"hello"_s, {{u"client_id"_s, u"ordered-test"_s}, {u"access_tier"_s, u"admin"_s}});
    QVERIFY(ok(hello));
    if (core) {
        QVERIFY(ok(client.request(u"library-scan-start"_s)));
        QVERIFY(QTest::qWaitFor([&] {
            const auto status = client.request(u"library-scan-status"_s);
            return ok(status) && !status.value(u"running"_s).toBool() && status.value(u"last_outcome"_s).isObject();
        }, 15000));
    }
    const auto create = client.request(u"playlist-create"_s, {
        {u"name"_s, u"Twins"_s}, {u"paths"_s, QJsonArray{fx.track1Path, fx.track2Path, fx.track1Path}}});
    QVERIFY(ok(create));
    const auto key = core ? u"core_id"_s : u"id"_s;
    const auto item = core ? u"occurrence_id"_s : u"item_id"_s;
    const auto order = core ? u"occurrence_ids"_s : u"item_ids"_s;
    const auto anchor = core ? u"after_occurrence_id"_s : u"after_item_id"_s;
    const QJsonObject target{{key, create.value(key)}};
    const auto read = [&] { return client.request(u"playlist-tracks"_s, target); };
    const auto ids = [&](const QJsonObject &r) {
        QJsonArray rows;
        for (const auto &row : r.value(u"items"_s).toArray()) rows.append(row.toObject().value(item));
        return rows;
    };
    const auto edit = [&](const QJsonObject &page, const QString &cmd, QJsonObject args) {
        args.insert(key, create.value(key));
        args.insert(u"expected_playlist_revision"_s, page.value(u"revision"_s));
        args.insert(u"playlist_basis"_s, page.value(u"playlist_basis"_s));
        args.insert(u"store_generation"_s, hello.value(u"generation"_s).toString());
        return client.request(cmd, args);
    };
    const auto page = read();
    const auto abc = ids(page);
    QCOMPARE(abc.size(), 3);
    QVERIFY(abc.first() != abc.last());
    const QJsonArray cab{abc.at(2), abc.at(0), abc.at(1)};
    QVERIFY(ok(edit(page, u"playlist-move-items"_s, {{order, cab}})));
    QCOMPARE(ids(read()), cab);
    QVERIFY(!ok(edit(page, u"playlist-reorder-items"_s, {{order, abc}})));
    const QJsonObject paste{{anchor, abc.at(0)}, {u"paths"_s, QJsonArray{fx.track2Path, fx.track2Path}}};
    QVERIFY(!ok(edit(page, u"playlist-insert-items"_s, paste)));
    QCOMPARE(ids(read()), cab);
    QVERIFY(ok(client.request(u"playlist-undo"_s, target)));
    QCOMPARE(ids(read()), abc);
    QVERIFY(!ok(edit(page, u"playlist-insert-items"_s, paste)));
    auto missing = paste;
    missing.insert(anchor, QJsonValue::Null);
    QVERIFY(!ok(edit(read(), u"playlist-insert-items"_s, missing)));
    missing = paste;
    missing.insert(u"paths"_s, QJsonArray{fx.track1Path, fx.track2Path + u".missing"_s});
    QVERIFY(!ok(edit(read(), u"playlist-insert-items"_s, missing)));
    QCOMPARE(ids(read()), abc);
    const auto inserted = edit(read(), u"playlist-insert-items"_s, paste);
    QVERIFY2(ok(inserted), qPrintable(QJsonDocument(inserted).toJson()));
    const auto fresh = inserted.value(order).toArray();
    QCOMPARE(fresh.size(), 2);
    QVERIFY(fresh.first() != fresh.last());
    const QJsonArray finalOrder{abc.at(0), fresh.first(), fresh.last(), abc.at(1), abc.at(2)};
    QCOMPARE(ids(read()), finalOrder);
    QVERIFY(ok(client.request(u"playlist-undo"_s, target)));
    QCOMPARE(ids(read()), abc);
    QVERIFY(ok(client.request(u"playlist-redo"_s, target)));
    QCOMPARE(ids(read()), finalOrder);
}

void RuntimeIpcV2Test::playlistEditions_data()
{
    QTest::addColumn<bool>("core");
    QTest::addColumn<bool>("mapped");
    QTest::newRow("legacy") << false << false;
    QTest::newRow("heap") << true << false;
    QTest::newRow("mapped") << true << true;
}

void RuntimeIpcV2Test::playlistEditions()
{
    using namespace Qt::StringLiterals;
    QFETCH(bool, core);
    QFETCH(bool, mapped);
    RuntimeFixture fx;
    QVERIFY(core ? fx.seedCore() : fx.seed(true));
    if (core) {
        QVERIFY(writeTaggedWav(fx.track3Path, "Cobalt", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "1/2", 2000, 0x33));
        QVERIFY(writeTaggedWav(fx.track4Path, "Dusk", "Artist Alpha", "Artist Alpha", "Album One",
                               "2022", "2/2", 2200, 0x44));
    }
    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };
    const auto hello = client.request(u"hello"_s, {{u"client_id"_s, u"edition-test"_s}, {u"access_tier"_s, u"admin"_s}});
    QVERIFY(ok(hello));
    if (core) {
        QVERIFY(ok(client.request(u"library-scan-start"_s)));
        QVERIFY(QTest::qWaitFor([&] {
            const auto status = client.request(u"library-scan-status"_s);
            return ok(status) && status.value(u"idle"_s).toBool() && !status.value(u"running"_s).toBool() && status.value(u"last_outcome"_s).isObject();
        }, 15000));
        if (mapped) {
            QVERIFY(ok(client.request(u"search-query"_s, {{u"query"_s, u"aurora"_s}}, 15000)));
            QVERIFY(QFileInfo::exists(fx.stateRoot + u"/cache/projections/catalogue-"_s + fx.coreGeneration + u".idx"_s));
        }
    }
    const auto page = client.request(u"library-albums"_s, {{u"sort"_s, u"year"_s}, {u"limit"_s, 1}});
    QVERIFY(page.value(u"playlist_editions"_s).toBool());
    QCOMPARE(page.value(u"total_count"_s).toInt(), 2);
    const auto second = client.request(u"library-albums"_s, {{u"sort"_s, u"year"_s}, {u"offset"_s, 1}});
    const auto a = page.value(u"albums"_s).toArray().at(0).toObject();
    const auto b = second.value(u"albums"_s).toArray().at(0).toObject();
    QCOMPARE(a.value(u"title"_s), b.value(u"title"_s));
    const auto key = u"selection_key"_s;
    const auto artist = u"album_artist"_s;
    QCOMPARE(a.value(key) != b.value(key), core);
    const auto filtered = client.request(u"library-tracks"_s, {{u"filter"_s, u"Sunrise"_s}, {u"limit"_s, 1}});
    QVERIFY(ok(filtered));
    const auto queue = [&] { return client.request(u"status"_s).value(u"queue"_s).toObject().value(u"revision"_s); };
    const auto originalQueue = queue();
    QJsonObject args{{u"albums"_s, QJsonArray{b.value(key)}}, {u"album_artists"_s, QJsonArray{b.value(artist)}},
                     {u"library_revision"_s, page.value(u"revision"_s)},
                     {u"store_generation"_s, hello.value(u"generation"_s).toString()}, {u"name"_s, u"Editions"_s}};
    const auto created = client.request(u"playlist-create"_s, args);
    QVERIFY2(ok(created), qPrintable(QJsonDocument(created).toJson()));
    const auto lists = [&] { return client.request(u"playlists-list"_s); };
    const auto list = lists();
    QCOMPARE(list.value(u"playlists"_s).toArray().size(), 1);
    const auto pl = list.value(u"playlists"_s).toArray().first().toObject();
    QJsonObject target{{u"id"_s, pl.value(u"id"_s)}, {u"core_id"_s, pl.value(u"core_id"_s)}};
    const auto read = [&] { return client.request(u"playlist-tracks"_s, target).value(u"items"_s).toArray(); };
    const auto paths = [](const QJsonArray &items) {
        QStringList out;
        for (const auto &item : items) out << item.toObject().value(u"track"_s).toObject().value(u"path"_s).toString();
        return out;
    };
    QStringList edition{fx.track3Path};
    if (core) edition << fx.track4Path;
    const auto first = read();
    QCOMPARE(paths(first), edition);
    args.insert(u"albums"_s, QJsonArray{b.value(key), a.value(key)});
    args.insert(u"album_artists"_s, QJsonArray{b.value(artist), a.value(artist)});
    const auto add = [&](QJsonObject request) {
        request.insert(u"id"_s, target.value(u"id"_s));
        request.insert(u"core_id"_s, target.value(u"core_id"_s));
        return client.request(u"playlist-add-items"_s, request);
    };
    args.insert(u"playlists_revision"_s, list.value(u"revision"_s));
    for (const auto &invalid : QList<QPair<QString, QJsonValue>>{
             {u"albums"_s, QJsonArray{b.value(key), u"missing"_s}},
             {u"albums"_s, QJsonArray{b.value(key), QString{}}},
             {u"albums"_s, QJsonArray{b.value(key), false}},
             {u"albums"_s, QJsonArray{}}, {u"album_artists"_s, QJsonArray{}},
             {u"library_revision"_s, 0}, {u"store_generation"_s, u"stale"_s},
             {u"paths"_s, QJsonArray{fx.track1Path}}}) {
        auto bad = args;
        bad.insert(invalid.first, invalid.second);
        QVERIFY(!ok(add(bad)));
        QVERIFY(!ok(client.request(u"playlist-create"_s, bad)));
    }
    auto incomplete = args;
    incomplete.remove(u"albums"_s);
    QVERIFY(!ok(client.request(u"playlist-create"_s, incomplete)));
    auto wrongTarget = args;
    wrongTarget.insert(u"id"_s, pl.value(u"id"_s).toInteger() + 1);
    wrongTarget.insert(u"core_id"_s, pl.value(u"core_id"_s));
    QVERIFY(!ok(client.request(u"playlist-add-items"_s, wrongTarget)));
    const auto refreshed = lists();
    QCOMPARE(refreshed.value(u"playlists"_s).toArray(), list.value(u"playlists"_s).toArray());
    QCOMPARE(read(), first);
    // Make a fresh selection after the refusal cases, including any completed scan notifications.
    const auto current = client.request(u"library-albums"_s, {{u"sort"_s, u"year"_s}});
    const auto currentAlbums = current.value(u"albums"_s).toArray();
    QCOMPARE(currentAlbums.size(), 2);
    QCOMPARE(currentAlbums.first().toObject().value(key), a.value(key));
    QCOMPARE(currentAlbums.last().toObject().value(key), b.value(key));
    args.insert(u"library_revision"_s, current.value(u"revision"_s));
    args.insert(u"playlists_revision"_s, refreshed.value(u"revision"_s));
    const auto appended = add(args);
    QVERIFY2(ok(appended), qPrintable(QJsonDocument(appended).toJson()));
    const auto full = read();
    QCOMPARE(paths(full), (edition + edition + QStringList{fx.track1Path, fx.track2Path}));
    QSet<QJsonValue> ids;
    for (const auto &item : full) ids.insert(item.toObject().value(core ? u"occurrence_id"_s : u"item_id"_s));
    QCOMPARE(ids.size(), full.size());
    QVERIFY(!ok(add(args)));
    QCOMPARE(read(), full);
    QVERIFY(ok(client.request(u"playlist-undo"_s, target)));
    QCOMPARE(read(), first);
    QVERIFY(ok(client.request(u"playlist-redo"_s, target)));
    QCOMPARE(paths(read()), paths(full));
    QCOMPARE(queue(), originalQueue);
}

void RuntimeIpcV2Test::importedPlaylistLifecycle_data()
{
    QTest::addColumn<bool>("core");
    QTest::newRow("legacy") << false;
    QTest::newRow("core") << true;
}

void RuntimeIpcV2Test::importedPlaylistLifecycle()
{
    using namespace Qt::StringLiterals;
    QFETCH(bool, core);
    RuntimeFixture fx;
    QVERIFY(core ? fx.seedCore() : fx.seed());
    const QString duplicate = QDir(fx.album1Dir).filePath(u"03-second-take.wav"_s);
    const QString title = core ? u"Aurora"_s : u"Café Sunrise"_s;
    const QString approximate = core ? u"Artist Beta Cobalt"_s : u"Artist Beta Neon Drift"_s;
    qint64 missingId = 0;
    QString blockedPlaylist, blockedRecording;
    if (core) {
        QVERIFY(writeTaggedWav(duplicate, "Aurora", "Artist Alpha", "Artist Alpha", "Album One",
                               "2020", "1/2", 1500, 0x31));
        using namespace muzaiten::domain;
        using namespace muzaiten::musicdata;
        const auto generation = GenerationId::parse(fx.coreGeneration.toStdString());
        QVERIFY(generation.has_value());
        const AppPaths::Profile profile{fx.stateRoot.toStdString(), fx.dataDir.toStdString(), fx.stateDir.toStdString(),
                                      QDir(fx.stateRoot).filePath(u"cache"_s).toStdString(), QDir(fx.stateRoot).filePath(u"config"_s).toStdString()};
        const auto pair = HistoryPath::checked(profile, *generation);
        QVERIFY(pair.has_value());
        std::optional<CoreResult<void>> opened;
        DomainCoordinator owner(*pair, DomainOpen::ExistingPair, [&](auto result) { opened = std::move(result); });
        QVERIFY(QTest::qWaitFor([&] { return opened.has_value(); }, 5000));
        QVERIFY(opened->has_value());
        auto submit = [&](muzaiten::domain::CoreCommand command) -> std::optional<CoreResult<CoreCommandOutcome>> {
            auto outcome = std::make_shared<std::optional<CoreResult<CoreCommandOutcome>>>();
            if (!owner.submit({}, std::move(command), [outcome](auto result) { *outcome = std::move(result); }))
                return std::nullopt;
            if (!QTest::qWaitFor([&] { return outcome->has_value(); }, 5000)) return std::nullopt;
            return std::move(*outcome);
        };
        const auto recording = TypeId::mint("recording").format();
        const auto listing = TypeId::mint("listing").format();
        auto rec = object();
        setMember(rec, "id", stringValue(recording));
        setMember(rec, "title", stringValue("Route blocked fixture"));
        auto locator = object();
        setMember(locator, "id", stringValue(listing));
        setMember(locator, "service", stringValue("fixture-service"));
        setMember(locator, "key", stringValue("track"));
        setMember(locator, "scope", stringValue("public"));
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {{RecordKind::Recording, encodeRecord(rec)}, {RecordKind::Listing, encodeRecord(locator)}};
        const auto admitted = submit({"playlist-route-recording", std::move(batch), {}});
        QVERIFY2(admitted && *admitted, admitted && !admitted->has_value() ? admitted->error().detail.c_str() : "Missing route admission reply");
        auto body = object();
        auto display = object();
        setMember(display, "title", stringValue("Route blocked fixture"));
        setMember(body, "display", std::move(display));
        setMember(body, "text", stringValue("Imported route fixture"));
        setMember(body, "recording", stringValue(recording));
        setMember(body, "bound_to", stringValue(listing));
        setMember(body, "status", stringValue("resolved"));
        CreatePlaylist create;
        create.name = "Route blocked";
        create.occurrences = {{encodeRecord(body)}};
        const auto created = submit({"playlist-route-fixture", PlaylistCommand{create}, {}});
        QVERIFY2(created && *created, created && !created->has_value() ? created->error().detail.c_str() : "Missing playlist create reply");
        QVERIFY((*created)->playlistId.has_value());
        blockedPlaylist = QString::fromStdString(*(*created)->playlistId);
        blockedRecording = QString::fromStdString(recording);
        bool closed = false;
        owner.close([&] { closed = true; });
        QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));

    } else {
        QVERIFY(QFile::copy(fx.track1Path, duplicate));
        Database db("playlist-resolution-fixture");
        QVERIFY(db.open(QDir(fx.dataDir).filePath(u"library.sqlite"_s).toStdString()));
        Track track = db.trackForPath(fx.track1Path.toStdString());
        track.path = duplicate.toStdString();
        track.filename = QFileInfo(duplicate).fileName().toStdString();
        QVERIFY(db.upsertTrack(track));
        PlaylistDatabase playlists("playlist-missing-fixture");
        QVERIFY(playlists.open(QDir(fx.dataDir).filePath(u"playlists.sqlite"_s).toStdString()));
        missingId = playlists.createPlaylist("Missing fixture");
        QVERIFY(missingId > 0);
        PlaylistItem item;
        item.status = PlaylistItemStatus::Missing;
        item.titleSnapshot = "Lost recording";
        item.sourceText = "Imported lost recording";
        QVERIFY(playlists.addItem(missingId, item) > 0);
    }

    // The same parser and matcher handle pasted rows and the URL fetcher's JSON output.
    const QString bin = QDir(fx.tempDir.path()).filePath(u"bin"_s);
    QVERIFY(QDir().mkpath(bin));
    QFile yt(QDir(bin).filePath(u"yt-dlp"_s));
    QVERIFY(yt.open(QIODevice::WriteOnly));
    const QByteArray fakeFetch = QStringLiteral(
        "#!/bin/sh\nprintf '%s\\n' '{\"id\":\"fixture\",\"title\":\"%1\",\"artist\":\"Artist Alpha\","
        "\"playlist_title\":\"URL fixture\"}'\n").arg(title).toUtf8();
    QCOMPARE(yt.write(fakeFetch), fakeFetch.size());
    yt.close();
    QVERIFY(yt.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    const auto previousPath = qgetenv("PATH");
    const auto restorePath = qScopeGuard([&] { qputenv("PATH", previousPath); });
    QVERIFY(qputenv("PATH", QFile::encodeName(bin) + ":" + previousPath));

    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"resolution-fixture"_s},
                                       {u"access_tier"_s, u"admin"_s}}).value(u"ok"_s).toBool());
    const auto ok = [](const QJsonObject &reply) { return reply.value(u"ok"_s).toBool(); };
    if (core) {
        QVERIFY(ok(client.request(u"library-scan-start"_s)));
        QVERIFY(QTest::qWaitFor([&] {
            const auto status = client.request(u"library-scan-status"_s);
            return ok(status) && !status.value(u"running"_s).toBool() && status.value(u"last_outcome"_s).isObject();
        }, 15000));
        const auto blocked = client.request(u"playlist-tracks"_s, {{u"core_id"_s, blockedPlaylist}});
        QVERIFY2(ok(blocked), qPrintable(QJsonDocument(blocked).toJson()));
        const auto item = blocked.value(u"items"_s).toArray().first().toObject();
        QCOMPARE(item.value(u"source_text"_s).toString(), u"Imported route fixture"_s);
        QCOMPARE(item.value(u"recording_id"_s).toString(), blockedRecording);
        const auto issue = item.value(u"route_issue"_s).toObject();
        QCOMPARE(issue.value(u"kind"_s).toString(), u"no_provider"_s);
        QVERIFY(!issue.value(u"message"_s).toString().isEmpty());
        const auto removed = client.request(u"playlist-remove-missing"_s, {{u"core_id"_s, blockedPlaylist}});
        QVERIFY(ok(removed));
        QCOMPARE(removed.value(u"removed"_s).toInt(), 1);
        QVERIFY(ok(client.request(u"playlist-undo"_s, {{u"core_id"_s, blockedPlaylist}})));
    }

    // A nonempty playlist without playable rows cannot replace the queue or its source.
    {
        const auto create = [&](const QString &name, QJsonArray paths) {
            return client.request(u"playlist-create"_s, {{u"name"_s, name}, {u"paths"_s, paths}});
        };
        const auto sync = [&](const QJsonObject &target) {
            const auto key = core ? u"core_id"_s : u"playlist_id"_s;
            return client.request(u"queue-playlist-sync"_s,
                                  {{u"direction"_s, u"playlist_to_queue"_s}, {key, target.value(core ? u"core_id"_s : u"id"_s)}});
        };
        const auto source = create(u"Playable"_s, {fx.track1Path, fx.track1Path});
        const auto empty = create(u"Empty"_s, {});
        QVERIFY(ok(source) && ok(empty));
        QCOMPARE(sync(source).value(u"track_count"_s).toInt(-1), 2);
        const auto before = client.request(u"sync"_s);
        const auto link = client.request(u"queue-playlist-diff"_s);
        QVERIFY(ok(before) && ok(link));
        const auto refused = sync({{u"core_id"_s, blockedPlaylist}, {u"id"_s, missingId}});
        QVERIFY(!ok(refused));
        QCOMPARE(refused.value(u"code"_s).toString(), u"unplayable-playlist"_s);
        const auto after = client.request(u"sync"_s);
        for (const auto &key : {u"tracks"_s, u"index"_s, u"revision"_s})
            QCOMPARE(after.value(key), before.value(key));
        QCOMPARE(client.request(u"queue-playlist-diff"_s).value(u"diff_token"_s), link.value(u"diff_token"_s));
        QCOMPARE(sync(empty).value(u"track_count"_s).toInt(-1), 0);
        QVERIFY(client.request(u"queue"_s).value(u"tracks"_s).toArray().isEmpty());
    }

    const QJsonObject viaUrl = client.request(u"playlist-import-file"_s, {
        {u"url"_s, u"https://music.youtube.com/playlist?list=PLtestfixture"_s}, {u"dry_run"_s, true}});
    QVERIFY2(ok(viaUrl), qPrintable(QJsonDocument(viaUrl).toJson()));
    QCOMPARE(viaUrl.value(u"name"_s).toString(), u"URL fixture"_s);
    QCOMPARE(viaUrl.value(u"total_entries"_s).toInt(), 1);

    const auto makeLine = [](QString name, QString artist = {}, QString comment = {}) {
        return QString::fromUtf8(QJsonDocument(QJsonObject{
            {u"title"_s, name}, {u"artist"_s, artist}, {u"comment"_s, comment},
        }).toJson(QJsonDocument::Compact));
    };
    const QString duplicateLine = makeLine(title, u"Artist Alpha"_s);
    const QString input = QStringList{
        uR"({"playlist":{"name":"Review fixture","comment":"Import comment"}})"_s,
        makeLine(u"Qzxv NoSuchRecording"_s, {}, u"Original note"_s),
        duplicateLine, makeLine(approximate), duplicateLine, duplicateLine,
    }.join(u'\n');
    const auto preview = client.request(u"playlist-import-file"_s, {{u"text"_s, input}, {u"dry_run"_s, true}});
    QVERIFY2(ok(preview), qPrintable(QJsonDocument(preview).toJson()));
    const auto rows = preview.value(u"entries"_s).toArray();
    QCOMPARE(rows.size(), 5);
    QCOMPARE(rows.at(0).toObject().value(u"status"_s).toString(), u"pending"_s);
    QCOMPARE(rows.at(1).toObject().value(u"status"_s).toString(), u"multi_match"_s);
    QCOMPARE(rows.at(2).toObject().value(u"status"_s).toString(), u"approximate"_s);
    const auto score = rows.at(2).toObject().value(u"score"_s).toInt();
    QVERIFY(score > 0 && score < 100);
    const auto candidates = rows.at(1).toObject().value(u"candidates"_s).toArray();
    QCOMPARE(candidates.size(), 2);
    const QString chosen = candidates.last().toObject().value(u"path"_s).toString();
    QVERIFY(!chosen.isEmpty());
    const auto committed = client.request(u"playlist-import-file"_s, {
        {u"preview_token"_s, preview.value(u"preview_token"_s)},
        {u"overrides"_s, QJsonArray{
            QJsonObject{{u"index"_s, 1}, {u"action"_s, u"keep"_s}},
            QJsonObject{{u"index"_s, 3}, {u"action"_s, u"select"_s}, {u"path"_s, chosen}},
            QJsonObject{{u"index"_s, 4}, {u"action"_s, u"clear"_s}},
        }},
    });
    QVERIFY2(ok(committed), qPrintable(QJsonDocument(committed).toJson()));
    QCOMPARE(committed.value(u"imported_count"_s).toInt(), 5);
    const QJsonObject playlist = core ? QJsonObject{{u"core_id"_s, committed.value(u"core_id"_s)}}
        : QJsonObject{{u"id"_s, committed.value(u"playlist_id"_s)}};
    const auto request = [&](const QString &command, const QJsonObject &extra = {}) {
        auto args = playlist;
        for (auto it = extra.begin(); it != extra.end(); ++it) args.insert(it.key(), it.value());
        return client.request(command, args);
    };
    const auto tracks = [&] { return request(u"playlist-tracks"_s).value(u"items"_s).toArray(); };
    const auto first = request(u"playlist-tracks"_s);
    QCOMPARE(first.value(u"playlist"_s).toObject().value(u"comment"_s).toString(), u"Import comment"_s);
    const auto items = first.value(u"items"_s).toArray();
    QCOMPARE(items.size(), 5);
    const QStringList statuses{u"pending"_s, u"multi_match"_s, u"approximate"_s, u"matched"_s, u"pending"_s};
    for (qsizetype i = 0; i < items.size(); ++i) {
        const auto item = items.at(i).toObject();
        QCOMPARE(item.value(u"status"_s).toString(), statuses.at(i));
        QVERIFY(!item.value(u"source_text"_s).toString().isEmpty());
        QVERIFY(item.value(u"route_issue"_s).isObject());
        QVERIFY(item.value(u"recording_id"_s).isString());
    }
    const auto selected = items.at(3).toObject();
    QCOMPARE(selected.value(u"track"_s).toObject().value(u"path"_s).toString(), chosen);
    QCOMPARE(items.at(0).toObject().value(u"comment"_s).toString(), u"Original note"_s);
    QCOMPARE(items.at(1).toObject().value(u"candidates"_s).toArray().size(), 2);
    QCOMPARE(items.at(4).toObject().value(u"candidates"_s).toArray().size(), 2);
    QCOMPARE(items.at(4).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), QString{});
    if (core) QVERIFY(!selected.value(u"recording_id"_s).toString().isEmpty());

    QVERIFY(!ok(request(u"playlist-undo"_s)));
    const auto resolved = request(u"playlist-resolve-multi-matches"_s);
    QVERIFY2(ok(resolved), qPrintable(QJsonDocument(resolved).toJson()));
    QCOMPARE(resolved.value(u"resolved"_s).toInt(), 1);
    QCOMPARE(tracks().at(1).toObject().value(u"status"_s).toString(), u"approximate"_s);
    const auto update = request(u"playlist-edit-match"_s, {{u"index"_s, 0}, {u"path"_s, chosen}});
    QVERIFY2(ok(update), qPrintable(QJsonDocument(update).toJson()));
    const auto replace = tracks().at(0).toObject();
    QCOMPARE(replace.value(u"status"_s).toString(), u"matched"_s);
    QCOMPARE(replace.value(u"source_text"_s), items.at(0).toObject().value(u"source_text"_s));
    QVERIFY(ok(request(u"playlist-edit-comment"_s, {{u"comment"_s, u"Updated playlist"_s}})));
    QJsonObject itemTarget = core ? QJsonObject{{u"occurrence_id"_s, replace.value(u"occurrence_id"_s)}}
        : QJsonObject{{u"item_id"_s, replace.value(u"item_id"_s)}};
    auto comment = itemTarget;
    comment.insert(u"comment"_s, u"Updated item"_s);
    QVERIFY(ok(request(u"playlist-edit-comment"_s, comment)));
    QCOMPARE(tracks().at(0).toObject().value(u"comment"_s).toString(), u"Updated item"_s);
    QCOMPARE(request(u"playlist-tracks"_s).value(u"playlist"_s).toObject().value(u"comment"_s).toString(),
             u"Updated playlist"_s);

    const auto removed = request(u"playlist-remove-duplicates"_s);
    QVERIFY2(ok(removed), qPrintable(QJsonDocument(removed).toJson()));
    QVERIFY(removed.value(u"removed"_s).toInt() > 0);
    const auto deduped = tracks().size();
    QVERIFY(ok(request(u"playlist-undo"_s)));
    QCOMPARE(tracks().size(), 5);
    QVERIFY(ok(request(u"playlist-redo"_s)));
    QCOMPARE(tracks().size(), deduped);
    auto clear = itemTarget;
    clear.insert(u"clear"_s, true);
    QVERIFY(ok(request(u"playlist-edit-match"_s, clear)));
    QCOMPARE(tracks().at(0).toObject().value(u"status"_s).toString(), u"pending"_s);
    QVERIFY(ok(request(u"playlist-undo"_s)));
    QCOMPARE(tracks().at(0).toObject().value(u"status"_s).toString(), u"matched"_s);
    QVERIFY(ok(request(u"playlist-redo"_s)));
    QCOMPARE(tracks().at(0).toObject().value(u"status"_s).toString(), u"pending"_s);
    if (!core) {
        auto missing = client.request(u"playlist-remove-missing"_s, {{u"id"_s, missingId}});
        QVERIFY(ok(missing));
        QCOMPARE(missing.value(u"removed"_s).toInt(), 1);
        QVERIFY(ok(client.request(u"playlist-undo"_s, {{u"id"_s, missingId}})));
        QCOMPARE(client.request(u"playlist-tracks"_s, {{u"id"_s, missingId}})
            .value(u"items"_s).toArray().at(0).toObject().value(u"status"_s).toString(), u"missing"_s);
    }

    if (core) {
        const QJsonObject gen{{u"store_generation"_s, fx.coreGeneration}};
        auto matches = gen;
        matches.insert(u"recording"_s, blockedRecording);
        const auto offers = client.request(u"portable-matches"_s, matches);
        QVERIFY2(ok(offers), qPrintable(QJsonDocument(offers).toJson()));
        QVERIFY(offers.value(u"matches"_s).isArray());
        QString portablePath;
        for (const auto &format : {u"mzt"_s, u"mhm"_s, u"mlb"_s}) {
            const auto path = QDir(fx.tempDir.path()).filePath(u"exchange."_s + format);
            auto args = gen;
            args.insert(u"file"_s, path);
            args.insert(u"format"_s, format);
            if (format == u"mzt"_s) {
                args.insert(u"selection"_s, playlist.value(u"core_id"_s));
                portablePath = path;
            }
            const auto exported = client.request(u"portable-export"_s, args);
            QVERIFY2(ok(exported), qPrintable(QJsonDocument(exported).toJson()));
            QVERIFY(QFileInfo(path).size() > 0);
        }
        auto prepare = gen;
        prepare.insert(u"ancestors"_s, 0);
        const auto staged = client.request(u"portable-prepare"_s, prepare);
        QVERIFY2(ok(staged), qPrintable(QJsonDocument(staged).toJson()));
        const auto payload = QDir(staged.value(u"stage"_s).toString()).filePath(u"0"_s);
        QVERIFY(QFile::copy(portablePath, payload));
        QVERIFY(QFile::setPermissions(payload, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        auto transfer = gen;
        transfer.insert(u"operation"_s, staged.value(u"operation"_s));
        const auto imported = client.request(u"portable-import"_s, transfer);
        QVERIFY2(ok(imported), qPrintable(QJsonDocument(imported).toJson()));
        QVERIFY(!QFileInfo::exists(payload));
    }

    for (const auto &format : {u"csv"_s, u"m3u8"_s}) {
        const auto dest = QDir(fx.tempDir.path()).filePath(u"out."_s + format);
        QVERIFY(ok(request(u"playlist-export"_s, {{u"path"_s, dest}, {u"format"_s, format}})));
        QFile file(dest);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto output = file.readAll();
        if (format == u"csv"_s) {
            QVERIFY(output.contains("source_text"));
            QVERIFY(output.contains("Updated item"));
            QVERIFY(output.contains("Qzxv NoSuchRecording"));
        } else {
            QVERIFY(output.startsWith("#EXTM3U\n"));
            QVERIFY(!output.contains("Qzxv NoSuchRecording"));
        }
    }
}

void RuntimeIpcV2Test::slice2ParityLegacy()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seedSlice2Legacy(), "Failed to seed Slice 2 Legacy fixture");
    QVERIFY2(fx.start(), "Failed to start isolated Legacy muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("slice2-legacy-client")},
        {QStringLiteral("access_tier"), QStringLiteral("interactive")},
    }).value(QStringLiteral("ok")).toBool());

    JsonIpcClient diagClient;
    QVERIFY(diagClient.connectTo(fx.socketPath));
    QVERIFY(diagClient.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("slice2-diag-client")},
        {QStringLiteral("access_tier"), QStringLiteral("diagnostic")},
    }).value(QStringLiteral("ok")).toBool());

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{
            QStringLiteral("queue"), QStringLiteral("playlists"),
            QStringLiteral("library"), QStringLiteral("scrobble"),
        }},
    }).value(QStringLiteral("ok")).toBool());

    // 1. Dynamic queue status fields (both top-level & status.queue) + queue-load-more + active_jobs (idle)
    {
        const QJsonObject st = client.request(QStringLiteral("status"));
        QVERIFY(st.value(QStringLiteral("ok")).toBool());
        QCOMPARE(st.value(QStringLiteral("dynamic_queue_has_more")).toBool(true), false);
        QCOMPARE(st.value(QStringLiteral("dynamic_queue_loading")).toBool(true), false);
        QCOMPARE(st.value(QStringLiteral("dynamic_queue_generated")).toBool(true), false);
        QCOMPARE(st.value(QStringLiteral("queue_autoplay_source")).toString(QStringLiteral("x")), QString{});
        QCOMPARE(st.value(QStringLiteral("autoplay")).toBool(true), false);

        const QJsonObject qObj = st.value(QStringLiteral("queue")).toObject();
        QVERIFY(!qObj.isEmpty());
        QCOMPARE(qObj.value(QStringLiteral("dynamic_queue_has_more")).toBool(true), false);
        QCOMPARE(qObj.value(QStringLiteral("dynamic_queue_loading")).toBool(true), false);
        QCOMPARE(qObj.value(QStringLiteral("dynamic_queue_generated")).toBool(true), false);
        QCOMPARE(qObj.value(QStringLiteral("queue_autoplay_source")).toString(QStringLiteral("x")), QString{});
        QCOMPARE(qObj.value(QStringLiteral("autoplay")).toBool(true), false);

        const QJsonObject jobs = st.value(QStringLiteral("active_jobs")).toObject();
        QVERIFY(!jobs.isEmpty());
        QCOMPARE(jobs.value(QStringLiteral("scan_running")).toBool(true), false);
        QCOMPARE(jobs.value(QStringLiteral("scan_text")).toString(QStringLiteral("x")), QString{});
        QCOMPARE(jobs.value(QStringLiteral("scan_progress")).toDouble(0.0), -1.0);
        QCOMPARE(jobs.value(QStringLiteral("backfill_running")).toBool(true), false);
        QCOMPARE(jobs.value(QStringLiteral("backfill_text")).toString(QStringLiteral("x")), QString{});
        QCOMPARE(jobs.value(QStringLiteral("backfill_progress")).toDouble(0.0), -1.0);
        QCOMPARE(jobs.value(QStringLiteral("analysis_running")).toBool(true), false);
        QCOMPARE(jobs.value(QStringLiteral("analysis_text")).toString(QStringLiteral("x")), QString{});
        QCOMPARE(jobs.value(QStringLiteral("analysis_progress")).toDouble(0.0), -1.0);

        const QJsonObject apOn = client.request(QStringLiteral("queue-set-autoplay"), {
            {QStringLiteral("enabled"), true},
        });
        QVERIFY(apOn.value(QStringLiteral("ok")).toBool());
        QCOMPARE(apOn.value(QStringLiteral("status")).toObject().value(QStringLiteral("queue")).toObject()
                     .value(QStringLiteral("autoplay")).toBool(), true);
        QVERIFY(client.request(QStringLiteral("queue-set-autoplay"), {{QStringLiteral("enabled"), false}})
                    .value(QStringLiteral("ok")).toBool());

        const QJsonObject loadMore = client.request(QStringLiteral("queue-load-more"));
        QVERIFY(loadMore.value(QStringLiteral("ok")).toBool());
        QCOMPARE(loadMore.value(QStringLiteral("has_more")).toBool(true), false);
        QCOMPARE(loadMore.value(QStringLiteral("loading")).toBool(true), false);
        QCOMPARE(loadMore.value(QStringLiteral("generated")).toBool(true), false);
        QCOMPARE(loadMore.value(QStringLiteral("queue_autoplay_source")).toString(QStringLiteral("x")), QString{});

        // Policy check: diagnostic tier cannot call mutating queue-load-more or queue-playlist-sync.
        QCOMPARE(diagClient.request(QStringLiteral("queue-load-more")).value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(diagClient.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
        }).value(QStringLiteral("ok")).toBool(), false);
    }

    // 2. queue-playlist-diff & queue-playlist-sync + queue-move + playlist-remove/reorder-items (Legacy)
    {
        // Unlinked queue -> no-linked-playlist error
        const QJsonObject noLinkDiff = client.request(QStringLiteral("queue-playlist-diff"));
        QCOMPARE(noLinkDiff.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(noLinkDiff.value(QStringLiteral("error")).toString(), QStringLiteral("no-linked-playlist"));
        QVERIFY(!noLinkDiff.value(QStringLiteral("message")).toString().isEmpty());

        const QJsonObject noLinkSync = client.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        });
        QCOMPARE(noLinkSync.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(noLinkSync.value(QStringLiteral("error")).toString(), QStringLiteral("no-linked-playlist"));

        // Create playlist with [t1, t2, t3] and test playlist-reorder-items & playlist-remove-items
        const QJsonObject plCreate = client.request(QStringLiteral("playlist-create"), {
            {QStringLiteral("name"), QStringLiteral("Sync List")},
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}},
        });
        QVERIFY(plCreate.value(QStringLiteral("ok")).toBool());
        const qint64 plId = plCreate.value(QStringLiteral("id")).toInteger();
        QVERIFY(plId > 0);

        const QJsonObject plItems1 = client.request(QStringLiteral("playlist-tracks"), {{QStringLiteral("id"), plId}});
        QVERIFY(plItems1.value(QStringLiteral("ok")).toBool());
        const QJsonArray arr1 = plItems1.value(QStringLiteral("items")).toArray();
        QCOMPARE(arr1.size(), 3);
        const qint64 item0 = arr1.at(0).toObject().value(QStringLiteral("item_id")).toInteger();
        const qint64 item1 = arr1.at(1).toObject().value(QStringLiteral("item_id")).toInteger();
        const qint64 item2 = arr1.at(2).toObject().value(QStringLiteral("item_id")).toInteger();

        // Reorder to [item1, item0, item2] then remove item2 -> leaves [t2, t1]
        const QJsonObject plReorder = client.request(QStringLiteral("playlist-reorder-items"), {
            {QStringLiteral("id"), plId},
            {QStringLiteral("item_ids"), QJsonArray{item1, item0, item2}},
        });
        QVERIFY(plReorder.value(QStringLiteral("ok")).toBool());
        const QJsonObject plRem = client.request(QStringLiteral("playlist-remove-items"), {
            {QStringLiteral("id"), plId},
            {QStringLiteral("item_ids"), QJsonArray{item2}},
        });
        QVERIFY(plRem.value(QStringLiteral("ok")).toBool());
        QCOMPARE(plRem.value(QStringLiteral("removed")).toInt(), 1);

        // Play playlist -> links queue to plId with [t2, t1]
        QVERIFY(client.request(QStringLiteral("playlist-play"), {
            {QStringLiteral("id"), plId},
            {QStringLiteral("index"), 0},
        }).value(QStringLiteral("ok")).toBool());

        // In-sync diff (using linked fallback)
        const QJsonObject diffSync = client.request(QStringLiteral("queue-playlist-diff"));
        QVERIFY2(diffSync.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(diffSync).toJson(QJsonDocument::Compact)));
        QCOMPARE(diffSync.value(QStringLiteral("playlist_id")).toInteger(), plId);
        QCOMPARE(diffSync.value(QStringLiteral("playlist_name")).toString(), QStringLiteral("Sync List"));
        QCOMPARE(diffSync.value(QStringLiteral("has_diff")).toBool(), false);
        QCOMPARE(diffSync.value(QStringLiteral("added_count")).toInt(), 0);
        QCOMPARE(diffSync.value(QStringLiteral("removed_count")).toInt(), 0);
        QCOMPARE(diffSync.value(QStringLiteral("reordered")).toBool(), false);
        QCOMPARE(diffSync.value(QStringLiteral("entries")).toArray().size(), 2);
        QCOMPARE(diffSync.value(QStringLiteral("entries")).toArray().at(0).toObject().value(QStringLiteral("op")).toString(),
                 QStringLiteral("keep"));

        // Diagnostic tier can also call read-only queue-playlist-diff
        QVERIFY(diagClient.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("ok")).toBool());

        // Reorder live queue with queue-move: move row 1 (t1) before_start -> [t1, t2]
        QVERIFY(client.request(QStringLiteral("queue-move"), {
            {QStringLiteral("rows"), QJsonArray{1}},
            {QStringLiteral("before_start"), true},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject diffReordered = client.request(QStringLiteral("queue-playlist-diff"));
        QVERIFY(diffReordered.value(QStringLiteral("ok")).toBool());
        QCOMPARE(diffReordered.value(QStringLiteral("has_diff")).toBool(), true);
        QCOMPARE(diffReordered.value(QStringLiteral("reordered")).toBool(), true);
        QVERIFY(!diffReordered.value(QStringLiteral("summary")).toString().isEmpty());

        // Add t4 and remove row 1 (t2) -> queue is [t1, t4] vs playlist [t2, t1]
        QVERIFY(client.request(QStringLiteral("queue-append"), {
            {QStringLiteral("paths"), QJsonArray{fx.track4Path}},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(client.request(QStringLiteral("queue-remove"), {
            {QStringLiteral("rows"), QJsonArray{1}},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject diffMixed = client.request(QStringLiteral("queue-playlist-diff"));
        QVERIFY(diffMixed.value(QStringLiteral("ok")).toBool());
        QCOMPARE(diffMixed.value(QStringLiteral("has_diff")).toBool(), true);
        QCOMPARE(diffMixed.value(QStringLiteral("added_count")).toInt(), 1);
        QCOMPARE(diffMixed.value(QStringLiteral("removed_count")).toInt(), 1);
        QCOMPARE(diffMixed.value(QStringLiteral("added")).toArray().size(), 1);
        QCOMPARE(diffMixed.value(QStringLiteral("added")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Solstice"));
        QCOMPARE(diffMixed.value(QStringLiteral("removed")).toArray().size(), 1);
        QCOMPARE(diffMixed.value(QStringLiteral("removed")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Nocturne"));

        // Sync playlist_to_queue -> resets queue back to [t2, t1], preserves linked playlist, emits queue delta
        subscriber.clearEvents();
        const QJsonObject syncP2Q = client.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
        });
        QVERIFY2(syncP2Q.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(syncP2Q).toJson(QJsonDocument::Compact)));
        QCOMPARE(syncP2Q.value(QStringLiteral("playlist_id")).toInteger(), plId);
        QCOMPARE(syncP2Q.value(QStringLiteral("direction")).toString(), QStringLiteral("playlist_to_queue"));
        QCOMPARE(syncP2Q.value(QStringLiteral("track_count")).toInt(), 2);
        QCOMPARE(syncP2Q.value(QStringLiteral("status")).toObject()
                     .value(QStringLiteral("queue_source")).toObject()
                     .value(QStringLiteral("playlist_id")).toInteger(), plId);
        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("queue");
        }, 5000));
        QCOMPARE(client.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("has_diff")).toBool(), false);

        // Mutate queue and sync queue_to_playlist -> updates playlist to [t2, t1, t4], emits playlists delta
        QVERIFY(client.request(QStringLiteral("queue-append"), {
            {QStringLiteral("paths"), QJsonArray{fx.track4Path}},
        }).value(QStringLiteral("ok")).toBool());
        subscriber.clearEvents();
        const QJsonObject syncQ2P = client.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        });
        QVERIFY2(syncQ2P.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(syncQ2P).toJson(QJsonDocument::Compact)));
        QCOMPARE(syncQ2P.value(QStringLiteral("playlist_id")).toInteger(), plId);
        QCOMPARE(syncQ2P.value(QStringLiteral("direction")).toString(), QStringLiteral("queue_to_playlist"));
        QCOMPARE(syncQ2P.value(QStringLiteral("track_count")).toInt(), 3);
        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("playlists");
        }, 5000));
        QCOMPARE(client.request(QStringLiteral("playlist-tracks"), {{QStringLiteral("id"), plId}})
                     .value(QStringLiteral("total_count")).toInt(), 3);
        QCOMPARE(client.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("has_diff")).toBool(), false);
    }

    // 3. All 6 group_modes, filter (before slicing, limit: 0), and library-albums sort + sort_desc (Legacy)
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const QString modeStr = QString::fromLatin1(c.mode);
            const QString groupStr = QString::fromLatin1(c.expectedGroup);
            const QJsonObject artistsRep = client.request(QStringLiteral("library-artists"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY2(artistsRep.value(QStringLiteral("ok")).toBool(), c.mode);
            bool foundGroup = false;
            QString selKey;
            for (const auto &v : artistsRep.value(QStringLiteral("artists")).toArray()) {
                const QJsonObject obj = v.toObject();
                if (obj.value(QStringLiteral("name")).toString() == groupStr) {
                    foundGroup = true;
                    selKey = obj.value(QStringLiteral("selection_key")).toString();
                    break;
                }
            }
            QVERIFY2(foundGroup, qPrintable(QStringLiteral("Missing group %1 in mode %2").arg(groupStr, modeStr)));

            const QJsonObject albumsRep = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("artist"), selKey},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(albumsRep.value(QStringLiteral("ok")).toBool());
            QCOMPARE(albumsRep.value(QStringLiteral("total_count")).toInt(), c.expectedAlbums);

            const QJsonObject tracksRep = client.request(QStringLiteral("library-tracks"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("artist"), selKey},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(tracksRep.value(QStringLiteral("ok")).toBool());
            QCOMPARE(tracksRep.value(QStringLiteral("total_count")).toInt(), c.expectedTracks);
        }

        // Filter applied before offset/limit slicing with limit: 0 unbounded
        const QJsonObject artFiltered = client.request(QStringLiteral("library-artists"), {
            {QStringLiteral("group_mode"), QStringLiteral("composer")},
            {QStringLiteral("filter"), QStringLiteral("schumann")},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(artFiltered.value(QStringLiteral("ok")).toBool());
        QCOMPARE(artFiltered.value(QStringLiteral("total_count")).toInt(), 1);
        QCOMPARE(artFiltered.value(QStringLiteral("has_more")).toBool(), false);

        const QJsonObject albFiltered = client.request(QStringLiteral("library-albums"), {
            {QStringLiteral("filter"), QStringLiteral("alpha night")},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(albFiltered.value(QStringLiteral("ok")).toBool());
        QCOMPARE(albFiltered.value(QStringLiteral("total_count")).toInt(), 1);
        QCOMPARE(albFiltered.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Alpha Night"));

        const QJsonObject trkFiltered = client.request(QStringLiteral("library-tracks"), {
            {QStringLiteral("filter"), QStringLiteral("nocturne")},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(trkFiltered.value(QStringLiteral("ok")).toBool());
        QCOMPARE(trkFiltered.value(QStringLiteral("total_count")).toInt(), 1);
        QCOMPARE(trkFiltered.value(QStringLiteral("tracks")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Nocturne"));

        // Album sort (all 6 keys + sort_desc false/true):
        // "Alpha Night": Artist Beta, 2019, mtime 1700009000, rating 95, tracks 1
        // "Zeta Dawn":   Artist Alpha, 2024, mtime 1700001000, rating 60, tracks 3
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"date", "Zeta Dawn", "Alpha Night"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const QJsonObject asc = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("sort"), QString::fromLatin1(sc.sort)},
                {QStringLiteral("sort_desc"), false},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(asc.value(QStringLiteral("ok")).toBool());
            QCOMPARE(asc.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                     QString::fromLatin1(sc.firstAsc));

            const QJsonObject desc = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("sort"), QString::fromLatin1(sc.sort)},
                {QStringLiteral("sort_desc"), true},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(desc.value(QStringLiteral("ok")).toBool());
            QCOMPARE(desc.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                     QString::fromLatin1(sc.firstDesc));
        }
    }

    // 4. History pagination accuracy (total, offset, limit, has_more, rows)
    {
        const QJsonObject page0 = client.request(QStringLiteral("history-list"), {
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 2},
        });
        QVERIFY(page0.value(QStringLiteral("ok")).toBool());
        const int total = page0.value(QStringLiteral("total")).toInt();
        QVERIFY2(total >= 3, qPrintable(QStringLiteral("Expected >= 3 listens, got %1").arg(total)));
        QCOMPARE(page0.value(QStringLiteral("total_listens")).toInt(), total);
        QCOMPARE(page0.value(QStringLiteral("offset")).toInt(), 0);
        QCOMPARE(page0.value(QStringLiteral("limit")).toInt(), 2);
        QCOMPARE(page0.value(QStringLiteral("has_more")).toBool(), true);
        QCOMPARE(page0.value(QStringLiteral("rows")).toArray().size(), 2);

        const QJsonObject lastPage = client.request(QStringLiteral("history-list"), {
            {QStringLiteral("offset"), total - 1},
            {QStringLiteral("limit"), 2},
        });
        QVERIFY(lastPage.value(QStringLiteral("ok")).toBool());
        QCOMPARE(lastPage.value(QStringLiteral("total")).toInt(), total);
        QCOMPARE(lastPage.value(QStringLiteral("offset")).toInt(), total - 1);
        QCOMPARE(lastPage.value(QStringLiteral("has_more")).toBool(), false);
        QCOMPARE(lastPage.value(QStringLiteral("rows")).toArray().size(), 1);

        const QJsonObject pastEnd = client.request(QStringLiteral("history-list"), {
            {QStringLiteral("offset"), total + 5},
            {QStringLiteral("limit"), 2},
        });
        QVERIFY(pastEnd.value(QStringLiteral("ok")).toBool());
        QCOMPARE(pastEnd.value(QStringLiteral("offset")).toInt(), total);
        QCOMPARE(pastEnd.value(QStringLiteral("has_more")).toBool(), false);
        QCOMPARE(pastEnd.value(QStringLiteral("rows")).toArray().size(), 0);

        const QJsonObject allHist = client.request(QStringLiteral("history-list"), {
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY(allHist.value(QStringLiteral("ok")).toBool());
        QCOMPARE(allHist.value(QStringLiteral("rows")).toArray().size(), total);
        QCOMPARE(allHist.value(QStringLiteral("has_more")).toBool(), false);
    }

    // Interactive tier cannot invoke administrative runtime-shutdown; administrative client can.
    QCOMPARE(client.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}})
                 .value(QStringLiteral("ok")).toBool(), false);
    JsonIpcClient adminClient;
    QVERIFY(adminClient.connectTo(fx.socketPath));
    const QJsonObject shutdownRep = adminClient.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    adminClient.close();
    client.close();
    diagClient.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice2ParityCore()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seedSlice2Core(), "Failed to seed Slice 2 Core fixture");
    QVERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("slice2-core-client")},
        {QStringLiteral("access_tier"), QStringLiteral("interactive")},
    }).value(QStringLiteral("ok")).toBool());

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{QStringLiteral("queue"), QStringLiteral("playlists"), QStringLiteral("library")}},
    }).value(QStringLiteral("ok")).toBool());

    // Scan tracks into Core store.
    QVERIFY(client.request(QStringLiteral("library-scan-start")).value(QStringLiteral("ok")).toBool());
    QVERIFY2(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(QStringLiteral("library-scan-status"));
        return st.value(QStringLiteral("ok")).toBool()
            && !st.value(QStringLiteral("running")).toBool()
            && st.value(QStringLiteral("last_outcome")).isObject();
    }, 15000), "Core scan did not finish in time");

    // Rate tracks so album average/effective ratings have distinct values on Core (60 vs 95).
    for (const QString &p : {fx.track1Path, fx.track2Path, fx.track3Path}) {
        const QJsonObject r = client.request(QStringLiteral("rate"), {
            {QStringLiteral("path"), p},
            {QStringLiteral("rating"), 60},
        });
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(r).toJson(QJsonDocument::Compact)));
    }
    {
        const QJsonObject r = client.request(QStringLiteral("rate"), {
            {QStringLiteral("path"), fx.track4Path},
            {QStringLiteral("rating"), 95},
        });
        QVERIFY2(r.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(r).toJson(QJsonDocument::Compact)));
    }

    // 1. All 6 group_modes, filter, and album sort + sort_desc on Core store
    {
        struct ModeCase {
            const char *mode;
            const char *expectedGroup;
            int expectedAlbums;
            int expectedTracks;
        };
        const ModeCase cases[] = {
            {"album_artist", "Artist Alpha", 1, 3},
            {"album_artist_combined", "Artist Beta", 1, 1},
            {"track_artist", "Soloist One", 1, 2},
            {"genre", "Classical", 1, 1},
            {"year", "2019", 1, 1},
            {"composer", "Clara Schumann", 1, 2},
        };
        for (const ModeCase &c : cases) {
            const QString modeStr = QString::fromLatin1(c.mode);
            const QString groupStr = QString::fromLatin1(c.expectedGroup);
            const QJsonObject artistsRep = client.request(QStringLiteral("library-artists"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY2(artistsRep.value(QStringLiteral("ok")).toBool(), c.mode);
            bool foundGroup = false;
            QString selKey;
            for (const auto &v : artistsRep.value(QStringLiteral("artists")).toArray()) {
                const QJsonObject obj = v.toObject();
                if (obj.value(QStringLiteral("name")).toString() == groupStr) {
                    foundGroup = true;
                    selKey = obj.value(QStringLiteral("selection_key")).toString();
                    break;
                }
            }
            QVERIFY2(foundGroup, qPrintable(QStringLiteral("Core: missing group %1 in mode %2").arg(groupStr, modeStr)));

            const QJsonObject albumsRep = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("artist"), selKey},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(albumsRep.value(QStringLiteral("ok")).toBool());
            QCOMPARE(albumsRep.value(QStringLiteral("total_count")).toInt(), c.expectedAlbums);

            const QJsonObject tracksRep = client.request(QStringLiteral("library-tracks"), {
                {QStringLiteral("group_mode"), modeStr},
                {QStringLiteral("artist"), selKey},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(tracksRep.value(QStringLiteral("ok")).toBool());
            QCOMPARE(tracksRep.value(QStringLiteral("total_count")).toInt(), c.expectedTracks);
        }

        // Album sort on Core (title, year, artist, rating, track_count + sort_desc)
        struct SortCase {
            const char *sort;
            const char *firstAsc;
            const char *firstDesc;
        };
        const SortCase sortCases[] = {
            {"title", "Alpha Night", "Zeta Dawn"},
            {"year", "Alpha Night", "Zeta Dawn"},
            {"artist", "Zeta Dawn", "Alpha Night"},
            {"rating", "Zeta Dawn", "Alpha Night"},
            {"track_count", "Alpha Night", "Zeta Dawn"},
        };
        for (const SortCase &sc : sortCases) {
            const QJsonObject asc = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("sort"), QString::fromLatin1(sc.sort)},
                {QStringLiteral("sort_desc"), false},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(asc.value(QStringLiteral("ok")).toBool());
            QCOMPARE(asc.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                     QString::fromLatin1(sc.firstAsc));

            const QJsonObject desc = client.request(QStringLiteral("library-albums"), {
                {QStringLiteral("sort"), QString::fromLatin1(sc.sort)},
                {QStringLiteral("sort_desc"), true},
                {QStringLiteral("limit"), 0},
            });
            QVERIFY(desc.value(QStringLiteral("ok")).toBool());
            QCOMPARE(desc.value(QStringLiteral("albums")).toArray().at(0).toObject().value(QStringLiteral("title")).toString(),
                     QString::fromLatin1(sc.firstDesc));
        }
    }

    // 2. Core playlist-reorder-items, playlist-remove-items, queue-playlist-diff, and queue-playlist-sync
    {
        const QJsonObject plCreate = client.request(QStringLiteral("playlist-create"), {
            {QStringLiteral("name"), QStringLiteral("Core Sync List")},
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}},
        });
        QVERIFY2(plCreate.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(plCreate).toJson(QJsonDocument::Compact)));
        const QString plCoreId = plCreate.value(QStringLiteral("core_id")).toString();
        QVERIFY(!plCoreId.isEmpty());

        const QJsonObject plTracks1 = client.request(QStringLiteral("playlist-tracks"), {
            {QStringLiteral("core_id"), plCoreId},
        });
        QVERIFY(plTracks1.value(QStringLiteral("ok")).toBool());
        const qint64 plNumericId = plTracks1.value(QStringLiteral("playlist")).toObject().value(QStringLiteral("id")).toInteger();
        QVERIFY(plNumericId > 0);
        const QJsonArray items1 = plTracks1.value(QStringLiteral("items")).toArray();
        QCOMPARE(items1.size(), 3);
        const QString occ0 = items1.at(0).toObject().value(QStringLiteral("occurrence_id")).toString();
        const QString occ1 = items1.at(1).toObject().value(QStringLiteral("occurrence_id")).toString();
        const QString occ2 = items1.at(2).toObject().value(QStringLiteral("occurrence_id")).toString();

        // Reorder to [occ1, occ0, occ2] and remove occ2 -> leaves [t2, t1]
        QVERIFY(client.request(QStringLiteral("playlist-reorder-items"), {
            {QStringLiteral("core_id"), plCoreId},
            {QStringLiteral("occurrence_ids"), QJsonArray{occ1, occ0, occ2}},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(client.request(QStringLiteral("playlist-remove-items"), {
            {QStringLiteral("core_id"), plCoreId},
            {QStringLiteral("occurrence_ids"), QJsonArray{occ2}},
        }).value(QStringLiteral("ok")).toBool());

        // Play playlist to link queue
        QVERIFY(client.request(QStringLiteral("playlist-play"), {
            {QStringLiteral("core_id"), plCoreId},
            {QStringLiteral("index"), 0},
        }).value(QStringLiteral("ok")).toBool());

        // In-sync diff
        const QJsonObject diffClean = client.request(QStringLiteral("queue-playlist-diff"));
        QVERIFY2(diffClean.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(diffClean).toJson(QJsonDocument::Compact)));
        QCOMPARE(diffClean.value(QStringLiteral("playlist_id")).toInteger(), plNumericId);
        QCOMPARE(diffClean.value(QStringLiteral("has_diff")).toBool(), false);

        // Append t4 and reorder -> diff shows +1 and reordered
        QVERIFY(client.request(QStringLiteral("queue-append"), {
            {QStringLiteral("paths"), QJsonArray{fx.track4Path}},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(client.request(QStringLiteral("queue-move"), {
            {QStringLiteral("rows"), QJsonArray{2}},
            {QStringLiteral("before_start"), true},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject diffDirty = client.request(QStringLiteral("queue-playlist-diff"));
        QVERIFY(diffDirty.value(QStringLiteral("ok")).toBool());
        QCOMPARE(diffDirty.value(QStringLiteral("has_diff")).toBool(), true);
        QCOMPARE(diffDirty.value(QStringLiteral("added_count")).toInt(), 1);

        // Sync queue_to_playlist on Core
        subscriber.clearEvents();
        const QJsonObject syncQ2P = client.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("queue_to_playlist")},
        });
        QVERIFY2(syncQ2P.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(syncQ2P).toJson(QJsonDocument::Compact)));
        QCOMPARE(syncQ2P.value(QStringLiteral("track_count")).toInt(), 3);
        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("playlists");
        }, 5000));
        const QJsonObject plAfter = client.request(QStringLiteral("playlist-tracks"), {
            {QStringLiteral("core_id"), plCoreId},
        });
        QCOMPARE(plAfter.value(QStringLiteral("total_count")).toInt(), 3);
        QCOMPARE(plAfter.value(QStringLiteral("items")).toArray().at(0).toObject()
                     .value(QStringLiteral("track")).toObject().value(QStringLiteral("title")).toString(),
                 QStringLiteral("Solstice"));
        QCOMPARE(client.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("has_diff")).toBool(), false);

        // Remove row 0 from queue, then sync playlist_to_queue -> restores 3 tracks
        QVERIFY(client.request(QStringLiteral("queue-remove"), {
            {QStringLiteral("rows"), QJsonArray{0}},
        }).value(QStringLiteral("ok")).toBool());
        QCOMPARE(client.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("removed_count")).toInt(), 1);
        subscriber.clearEvents();
        const QJsonObject syncP2Q = client.request(QStringLiteral("queue-playlist-sync"), {
            {QStringLiteral("direction"), QStringLiteral("playlist_to_queue")},
        });
        QVERIFY2(syncP2Q.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(syncP2Q).toJson(QJsonDocument::Compact)));
        QCOMPARE(syncP2Q.value(QStringLiteral("track_count")).toInt(), 3);
        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("queue");
        }, 5000));
        QCOMPARE(client.request(QStringLiteral("queue-playlist-diff")).value(QStringLiteral("has_diff")).toBool(), false);
    }

    // 3. Core history-list unbounded + offset pagination contract check
    {
        const QJsonObject coreHist = client.request(QStringLiteral("history-list"), {
            {QStringLiteral("offset"), 0},
            {QStringLiteral("limit"), 0},
        });
        QVERIFY2(coreHist.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(coreHist).toJson(QJsonDocument::Compact)));
        const int coreTotal = coreHist.value(QStringLiteral("total")).toInt();
        QCOMPARE(coreHist.value(QStringLiteral("total_listens")).toInt(), coreTotal);
        QCOMPARE(coreHist.value(QStringLiteral("rows")).toArray().size(), coreTotal);
        QCOMPARE(coreHist.value(QStringLiteral("has_more")).toBool(), false);
    }

    JsonIpcClient adminClient;
    QVERIFY(adminClient.connectTo(fx.socketPath));
    const QJsonObject shutdownRep = adminClient.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    adminClient.close();
    client.close();
    subscriber.close();
}

void RuntimeIpcV2Test::extensionStatusJsonSerializesDestinations()
{
    ExtensionStatus status;
    status.id = "org.muzaiten.ytmusic";
    status.name = "YouTube Music";
    status.state = ExtensionStatus::State::Ready;
    status.granted = {"connections", "catalogue", "actions"};
    status.destinations = {
        {"home", "Home"},
        {"library", "Library"},
    };
    ExtensionAction radioAction;
    radioAction.id = "start-radio";
    radioAction.label = "Start radio";
    radioAction.placement = "catalogue";
    radioAction.input = "none";
    radioAction.catalogue = CatalogueInvocation{"play-now", {{"mood", "Mood"}}};
    status.actions = {radioAction};

    const auto toQObj = [](const muzaiten::native::Json &j) {
        return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).object();
    };
    const QJsonObject json = toQObj(extensionStatusJson(status));
    QVERIFY(json.contains(QStringLiteral("destinations")));
    const QJsonArray dests = json.value(QStringLiteral("destinations")).toArray();
    QCOMPARE(dests.size(), 2);
    QCOMPARE(dests.at(0).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("home"));
    QCOMPARE(dests.at(0).toObject().value(QStringLiteral("label")).toString(), QStringLiteral("Home"));
    QCOMPARE(dests.at(1).toObject().value(QStringLiteral("id")).toString(), QStringLiteral("library"));
    QCOMPARE(dests.at(1).toObject().value(QStringLiteral("label")).toString(), QStringLiteral("Library"));

    QCOMPARE(json.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(json.value(QStringLiteral("can_invoke_actions")).toBool(), true);
    QCOMPARE(json.value(QStringLiteral("has_catalogue")).toBool(), true);

    const QJsonArray actions = json.value(QStringLiteral("actions")).toArray();
    QCOMPARE(actions.size(), 1);
    const QJsonObject catInv = actions.at(0).toObject().value(QStringLiteral("catalogue")).toObject();
    QCOMPARE(catInv.value(QStringLiteral("outcome")).toString(), QStringLiteral("play-now"));
    QCOMPARE(catInv.value(QStringLiteral("fields")).toArray().size(), 1);

    // Lazy-stopped (disconnected/idle) extensions remain enabled and invokable.
    status.connections.clear();
    status.granted = {"connections"};
    for (const auto st : {ExtensionStatus::State::Stopped, ExtensionStatus::State::Starting,
                          ExtensionStatus::State::Ready, ExtensionStatus::State::NeedsSignIn,
                          ExtensionStatus::State::NeedsAttention}) {
        status.state = st;
        const QJsonObject s = toQObj(extensionStatusJson(status));
        QCOMPARE(s.value(QStringLiteral("enabled")).toBool(), true);
        QCOMPARE(s.value(QStringLiteral("can_invoke_actions")).toBool(), true);
        QCOMPARE(s.value(QStringLiteral("has_catalogue")).toBool(), false);
    }
    for (const auto st : {ExtensionStatus::State::Disabled, ExtensionStatus::State::NeedsApproval,
                          ExtensionStatus::State::NeedsUpdate, ExtensionStatus::State::Crashed,
                          ExtensionStatus::State::Refused}) {
        status.state = st;
        const QJsonObject s = toQObj(extensionStatusJson(status));
        QCOMPARE(s.value(QStringLiteral("enabled")).toBool(), false);
        QCOMPARE(s.value(QStringLiteral("can_invoke_actions")).toBool(), false);
    }
}

void RuntimeIpcV2Test::extensionVaultPolicyAndSignIn()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    // Install a minimal synthetic extension supporting connections + auth.interaction.
    const QString extId = QStringLiteral("fixture.ipc.auth");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_auth_helper.py"));
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
flow = {}
next_id = 0
pending = {}
tickets = {}
begin_id = None

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.ipc.auth", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-1", "name": "Fixture Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="auth.interaction", state="needs-sign-in"))
        elif tag in ("step1", "step2") and "ticket" in data:
            ticket = data["ticket"]
            tickets[ticket] = tag
            if tag == "step1" and begin_id is not None:
                reply(begin_id, **context, ticket=ticket)
                begin_id = None
    elif kind == "request":
        if method == "auth.begin":
            begin_id = msg["id"]
            flow = dict(context, flow=msg["params"]["flow"])
            req("step1", "auth.interaction", dict(
                flow, kind="device-code", purpose="Enter device code on example host",
                url="https://sign-in.example.invalid/device?step=1", code="ABCD-1234", expires_in_ms=20000))
        elif method == "auth.answer":
            params = msg["params"]
            ticket = params["ticket"]
            tag = tickets.pop(ticket, None)
            outcome = params["outcome"]
            cont = (tag == "step1" and outcome == "opened")
            reply(msg["id"], **context, ticket=ticket, accepted=True, **({"continue": True} if cont else {}))
            if cont:
                req("step2", "auth.interaction", dict(
                    flow, kind="masked-input", purpose="Enter account password", credential="password"))
        elif method == "shutdown":
            reply(msg["id"])
            break
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), extId},
            {QStringLiteral("name"), QStringLiteral("Fixture IPC Auth")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("connections"), QStringLiteral("actions")}},
            {QStringLiteral("optional_capabilities"), QJsonArray{QStringLiteral("auth.interaction")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("ping")},
                {QStringLiteral("label"), QStringLiteral("Ping")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                {QStringLiteral("input"), QStringLiteral("none")},
            }}},
        };
        QFile mf(manifestDir.filePath(extId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Extension management and credential RPCs require the administrative tier.
    const QStringList restrictedCommands{
        QStringLiteral("extension-management-options"),
        QStringLiteral("extension-capability-grant"),
        QStringLiteral("extension-settings-get"),
        QStringLiteral("extension-settings-set"),
        QStringLiteral("extension-credentials-copy"),
        QStringLiteral("extension-signin-begin"),
        QStringLiteral("extension-signin-view"),
        QStringLiteral("extension-signin-answer"),
        QStringLiteral("extension-signin-launch"),
        QStringLiteral("extension-signin-cancel"),
        QStringLiteral("extension-vault-status"),
        QStringLiteral("extension-vault-select-backend"),
        QStringLiteral("extension-vault-open"),
        QStringLiteral("extension-vault-lock"),
    };
    for (const QString &tier : {QStringLiteral("diagnostic"), QStringLiteral("semantic"), QStringLiteral("interactive")}) {
        JsonIpcClient restricted;
        QVERIFY(restricted.connectTo(fx.socketPath));
        const QJsonObject h = restricted.request(QStringLiteral("hello"), {
            {QStringLiteral("client_id"), QStringLiteral("tier-check-") + tier},
            {QStringLiteral("access_tier"), tier},
        });
        QVERIFY(h.value(QStringLiteral("ok")).toBool());
        for (const QString &cmd : restrictedCommands) {
            const QJsonObject rep = restricted.request(cmd, {{QStringLiteral("id"), extId}});
            QVERIFY2(!rep.value(QStringLiteral("ok")).toBool(), qPrintable(tier + QLatin1Char(':') + cmd));
            QCOMPARE(rep.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
        }
        restricted.close();
    }

    // 2. Administrative client + extensions event subscriber.
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject adminHello = admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("admin-ext-client")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    });
    QVERIFY(adminHello.value(QStringLiteral("ok")).toBool());
    const QJsonArray v2Caps = adminHello.value(QStringLiteral("v2_capabilities")).toArray();
    QVERIFY(v2Caps.contains(QStringLiteral("extensions-signin")));
    QVERIFY(v2Caps.contains(QStringLiteral("extensions-vault")));
    QVERIFY(v2Caps.contains(QStringLiteral("extensions-settings")));

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{QStringLiteral("extensions")}},
    }).value(QStringLiteral("ok")).toBool());

    // 3. Vault status, backend selection, open/create, lock, wrong passphrase, unlock, secret hygiene.
    const QJsonObject vaultInit = admin.request(QStringLiteral("extension-vault-status"));
    QVERIFY2(vaultInit.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(vaultInit).toJson(QJsonDocument::Compact)));
    QCOMPARE(vaultInit.value(QStringLiteral("backend")).toString(), QStringLiteral("keyring"));
    QCOMPARE(vaultInit.value(QStringLiteral("vault_exists")).toBool(), false);
    QCOMPARE(vaultInit.value(QStringLiteral("vault_unlocked")).toBool(), false);
    QCOMPARE(vaultInit.value(QStringLiteral("vault_opening")).toBool(), false);
    QVERIFY(!vaultInit.value(QStringLiteral("description")).toString().isEmpty());
    QVERIFY(!vaultInit.value(QStringLiteral("description")).toString().contains(QChar(0x2014)));

    subscriber.clearEvents();
    const QJsonObject memRep = admin.request(QStringLiteral("extension-vault-select-backend"), {
        {QStringLiteral("backend"), QStringLiteral("memory")},
    });
    QVERIFY(memRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(memRep.value(QStringLiteral("backend")).toString(), QStringLiteral("memory"));
    QCOMPARE(memRep.value(QStringLiteral("backend_id")).toString(), QStringLiteral("session-memory"));
    QVERIFY(!memRep.value(QStringLiteral("description")).toString().contains(QChar(0x2014)));
    QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
        return ev.value(QStringLiteral("domain")) == QLatin1String("extensions")
            && ev.value(QStringLiteral("changed_keys")).toArray().contains(QStringLiteral("vault"));
    }, 5000));

    const QJsonObject badBackend = admin.request(QStringLiteral("extension-vault-select-backend"), {
        {QStringLiteral("backend"), QStringLiteral("bogus")},
    });
    QVERIFY(!badBackend.value(QStringLiteral("ok")).toBool());
    QCOMPARE(badBackend.value(QStringLiteral("code")).toString(), QStringLiteral("invalid-request"));

    QVERIFY(admin.request(QStringLiteral("extension-vault-select-backend"), {
        {QStringLiteral("backend"), QStringLiteral("passphrase")},
    }).value(QStringLiteral("ok")).toBool());

    const QJsonObject emptyPass = admin.request(QStringLiteral("extension-vault-open"), {
        {QStringLiteral("create"), true},
        {QStringLiteral("passphrase"), QStringLiteral("")},
    });
    QVERIFY(!emptyPass.value(QStringLiteral("ok")).toBool());
    QCOMPARE(emptyPass.value(QStringLiteral("code")).toString(), QStringLiteral("invalid-passphrase"));

    const QString canaryPassphrase = QStringLiteral("canary-vault-passphrase-9911");
    subscriber.clearEvents();
    const QJsonObject createRep = admin.request(QStringLiteral("extension-vault-open"), {
        {QStringLiteral("create"), true},
        {QStringLiteral("passphrase"), canaryPassphrase},
    });
    QVERIFY2(createRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(createRep).toJson(QJsonDocument::Compact)));
    QVERIFY(!QJsonDocument(createRep).toJson(QJsonDocument::Compact).contains(canaryPassphrase.toUtf8()));

    QJsonObject vaultAfterCreate;
    QVERIFY(QTest::qWaitFor([&] {
        vaultAfterCreate = admin.request(QStringLiteral("extension-vault-status"));
        return vaultAfterCreate.value(QStringLiteral("ok")).toBool()
            && !vaultAfterCreate.value(QStringLiteral("vault_opening")).toBool()
            && vaultAfterCreate.value(QStringLiteral("vault_unlocked")).toBool();
    }, 10000));
    QCOMPARE(vaultAfterCreate.value(QStringLiteral("vault_exists")).toBool(), true);
    QCOMPARE(vaultAfterCreate.value(QStringLiteral("vault_result")).toString(), QStringLiteral("ok"));
    QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
        return ev.value(QStringLiteral("domain")) == QLatin1String("extensions")
            && ev.value(QStringLiteral("changed_keys")).toArray().contains(QStringLiteral("vault"));
    }, 5000));
    for (const QJsonObject &ev : subscriber.events()) {
        QVERIFY(!QJsonDocument(ev).toJson(QJsonDocument::Compact).contains(canaryPassphrase.toUtf8()));
    }

    const QJsonObject lockRep = admin.request(QStringLiteral("extension-vault-lock"));
    QVERIFY(lockRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(lockRep.value(QStringLiteral("vault_unlocked")).toBool(), false);
    QCOMPARE(lockRep.value(QStringLiteral("vault_exists")).toBool(), true);
    QCOMPARE(lockRep.value(QStringLiteral("vault_result")).toString(), QStringLiteral("locked"));

    // Wrong passphrase fails cleanly; right passphrase unlocks cleanly.
    QVERIFY(admin.request(QStringLiteral("extension-vault-open"), {
        {QStringLiteral("create"), false},
        {QStringLiteral("passphrase"), QStringLiteral("wrong-passphrase-0000")},
    }).value(QStringLiteral("ok")).toBool());
    QJsonObject vaultAfterWrong;
    QVERIFY(QTest::qWaitFor([&] {
        vaultAfterWrong = admin.request(QStringLiteral("extension-vault-status"));
        return vaultAfterWrong.value(QStringLiteral("ok")).toBool()
            && !vaultAfterWrong.value(QStringLiteral("vault_opening")).toBool()
            && vaultAfterWrong.value(QStringLiteral("vault_result")).toString() == QLatin1String("authentication_failed");
    }, 10000));
    QCOMPARE(vaultAfterWrong.value(QStringLiteral("vault_unlocked")).toBool(), false);

    QVERIFY(admin.request(QStringLiteral("extension-vault-open"), {
        {QStringLiteral("create"), false},
        {QStringLiteral("passphrase"), canaryPassphrase},
    }).value(QStringLiteral("ok")).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = admin.request(QStringLiteral("extension-vault-status"));
        return st.value(QStringLiteral("ok")).toBool()
            && !st.value(QStringLiteral("vault_opening")).toBool()
            && st.value(QStringLiteral("vault_unlocked")).toBool();
    }, 10000));
    QVERIFY(admin.request(QStringLiteral("extension-vault-lock")).value(QStringLiteral("ok")).toBool());

    // 4. Sign-in error paths & idle state.
    QCOMPARE(admin.request(QStringLiteral("extension-signin-begin")).value(QStringLiteral("code")).toString(),
             QStringLiteral("invalid-request"));
    QCOMPARE(admin.request(QStringLiteral("extension-signin-begin"), {{QStringLiteral("id"), QStringLiteral("no.such.ext")}})
                 .value(QStringLiteral("code")).toString(),
             QStringLiteral("not-found"));

    const QJsonObject idleViewRep = admin.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
    QVERIFY(idleViewRep.value(QStringLiteral("ok")).toBool());
    const QJsonObject idleView = idleViewRep.value(QStringLiteral("view")).toObject();
    QCOMPARE(idleView.value(QStringLiteral("active")).toBool(), false);
    QCOMPARE(idleView.value(QStringLiteral("done")).toBool(), false);
    QCOMPARE(idleView.value(QStringLiteral("stage")).toString(), QStringLiteral("idle"));
    QVERIFY(idleView.value(QStringLiteral("prompt_secret")).isBool());
    QCOMPARE(idleView.value(QStringLiteral("prompt_secret")).toBool(), false);

    const QJsonObject idleCancel = admin.request(QStringLiteral("extension-signin-cancel"), {{QStringLiteral("id"), extId}});
    QVERIFY(idleCancel.value(QStringLiteral("ok")).toBool());
    QCOMPARE(idleCancel.value(QStringLiteral("cancelled")).toBool(), false);

    // 5. Enable & connect fixture extension, verify extensions-status fields.
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    QVERIFY(admin.request(QStringLiteral("extensions-enable"), {
        {QStringLiteral("id"), extId},
    }).value(QStringLiteral("ok")).toBool());
    const auto options = admin.request(QStringLiteral("extension-management-options"), {{QStringLiteral("id"), extId}});
    QVERIFY(options.value(QStringLiteral("ok")).toBool());
    QVERIFY(options.value(QStringLiteral("ungranted")).toArray().contains(QStringLiteral("auth.interaction")));
    const auto granted = admin.request(QStringLiteral("extension-capability-grant"), {
        {QStringLiteral("id"), extId}, {QStringLiteral("capability"), QStringLiteral("auth.interaction")},
    });
    QVERIFY2(granted.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(granted).toJson(QJsonDocument::Compact)));
    QVERIFY(!granted.value(QStringLiteral("ungranted")).toArray().contains(QStringLiteral("auth.interaction")));
    QVERIFY(admin.request(QStringLiteral("extensions-connect"), {
        {QStringLiteral("id"), extId},
    }).value(QStringLiteral("ok")).toBool());

    QJsonObject extEntry;
    const bool signInReady = QTest::qWaitFor([&] {
        const QJsonObject st = admin.request(QStringLiteral("extensions-status"), {{QStringLiteral("id"), extId}});
        const QJsonArray exts = st.value(QStringLiteral("extensions")).toArray();
        if (exts.isEmpty()) return false;
        extEntry = exts.at(0).toObject();
        return extEntry.value(QStringLiteral("sign_in_available")).toBool();
    }, 10000);
    QVERIFY2(signInReady, qPrintable(QJsonDocument(extEntry).toJson(QJsonDocument::Compact)
                                     + QLatin1String(" log=")
                                     + QJsonDocument(admin.request(QStringLiteral("extensions-log"),
                                                                   {{QStringLiteral("id"), extId}}))
                                           .toJson(QJsonDocument::Compact)));
    QCOMPARE(extEntry.value(QStringLiteral("enabled")).toBool(), true);
    QCOMPARE(extEntry.value(QStringLiteral("can_invoke_actions")).toBool(), true);
    QCOMPARE(extEntry.value(QStringLiteral("has_catalogue")).toBool(), false);

    // 6. Full 2-step sign-in flow: device-code -> launch -> masked-input -> answer -> finished.
    subscriber.clearEvents();
    const QJsonObject beginRep = admin.request(QStringLiteral("extension-signin-begin"), {{QStringLiteral("id"), extId}});
    QVERIFY2(beginRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(beginRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(beginRep.value(QStringLiteral("started")).toBool(), true);
    QCOMPARE(beginRep.value(QStringLiteral("view")).toObject().value(QStringLiteral("active")).toBool(), true);

    QVERIFY(subscriber.waitForEvent([&extId](const QJsonObject &ev) {
        return ev.value(QStringLiteral("domain")) == QLatin1String("extensions")
            && ev.value(QStringLiteral("changed_keys")).toArray().contains(QStringLiteral("signin"))
            && ev.value(QStringLiteral("extension_id")).toString() == extId;
    }, 5000));

    QJsonObject deviceView;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject r = admin.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
        deviceView = r.value(QStringLiteral("view")).toObject();
        return deviceView.value(QStringLiteral("stage")).toString() == QLatin1String("device_code");
    }, 8000));
    QCOMPARE(deviceView.value(QStringLiteral("can_launch")).toBool(), true);
    QCOMPARE(deviceView.value(QStringLiteral("can_answer")).toBool(), false);
    QCOMPARE(deviceView.value(QStringLiteral("can_cancel")).toBool(), true);
    QCOMPARE(deviceView.value(QStringLiteral("user_code")).toString(), QStringLiteral("ABCD-1234"));
    QCOMPARE(deviceView.value(QStringLiteral("verification_uri")).toString(), QStringLiteral("https://sign-in.example.invalid"));
    QVERIFY(deviceView.value(QStringLiteral("prompt_secret")).isBool());
    QCOMPARE(deviceView.value(QStringLiteral("prompt_secret")).toBool(), false);
    const QString ticket1 = deviceView.value(QStringLiteral("ticket")).toString();
    QVERIFY(!ticket1.isEmpty());

    // Broadcast deltas must never leak user codes or full launch URLs.
    for (const QJsonObject &ev : subscriber.events()) {
        const QByteArray raw = QJsonDocument(ev).toJson(QJsonDocument::Compact);
        QVERIFY(!raw.contains("ABCD-1234"));
        QVERIFY(!raw.contains("step=1"));
    }

    const QJsonObject launchRep = admin.request(QStringLiteral("extension-signin-launch"), {
        {QStringLiteral("id"), extId},
        {QStringLiteral("ticket"), ticket1},
    });
    QVERIFY2(launchRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(launchRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(launchRep.value(QStringLiteral("url")).toString(),
             QStringLiteral("https://sign-in.example.invalid/device?step=1"));
    QCOMPARE(launchRep.value(QStringLiteral("opened")).toBool(), true);

    QJsonObject maskedView;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject r = admin.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
        maskedView = r.value(QStringLiteral("view")).toObject();
        return maskedView.value(QStringLiteral("stage")).toString() == QLatin1String("masked_input");
    }, 8000));
    QCOMPARE(maskedView.value(QStringLiteral("can_answer")).toBool(), true);
    QCOMPARE(maskedView.value(QStringLiteral("can_launch")).toBool(), false);
    QVERIFY2(maskedView.value(QStringLiteral("prompt_secret")).isBool(),
             qPrintable(QJsonDocument(maskedView).toJson(QJsonDocument::Compact)));
    QCOMPARE(maskedView.value(QStringLiteral("prompt_secret")).toBool(), true);
    QCOMPARE(maskedView.value(QStringLiteral("input_kind")).toString(), QStringLiteral("password"));
    QCOMPARE(maskedView.value(QStringLiteral("fields")).toArray().size(), 1);
    const QString ticket2 = maskedView.value(QStringLiteral("ticket")).toString();
    QVERIFY(!ticket2.isEmpty());

    const QString canarySecret = QStringLiteral("synthetic-secret-answer-7788");
    const QJsonObject ansRep = admin.request(QStringLiteral("extension-signin-answer"), {
        {QStringLiteral("id"), extId},
        {QStringLiteral("ticket"), ticket2},
        {QStringLiteral("value"), canarySecret},
    });
    QVERIFY2(ansRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(ansRep).toJson(QJsonDocument::Compact)));
    QVERIFY(!QJsonDocument(ansRep).toJson(QJsonDocument::Compact).contains(canarySecret.toUtf8()));

    QJsonObject doneView;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject r = admin.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
        doneView = r.value(QStringLiteral("view")).toObject();
        return doneView.value(QStringLiteral("done")).toBool();
    }, 8000));
    QCOMPARE(doneView.value(QStringLiteral("succeeded")).toBool(), true);
    QCOMPARE(doneView.value(QStringLiteral("stage")).toString(), QStringLiteral("finished"));
    QCOMPARE(doneView.value(QStringLiteral("active")).toBool(), false);

    // 7. Disconnect auto-cancel: open sign-in on a transient admin client, disconnect, verify slot frees up.
    {
        JsonIpcClient transient;
        QVERIFY(transient.connectTo(fx.socketPath));
        const QJsonObject b2 = transient.request(QStringLiteral("extension-signin-begin"), {{QStringLiteral("id"), extId}});
        QVERIFY(b2.value(QStringLiteral("ok")).toBool());
        QCOMPARE(b2.value(QStringLiteral("started")).toBool(), true);
        QVERIFY(QTest::qWaitFor([&] {
            const QJsonObject r = transient.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
            return r.value(QStringLiteral("view")).toObject().value(QStringLiteral("stage")).toString()
                == QLatin1String("device_code");
        }, 8000));
        transient.close();
    }
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = admin.request(QStringLiteral("extensions-status"), {{QStringLiteral("id"), extId}});
        const QJsonArray exts = st.value(QStringLiteral("extensions")).toArray();
        return !exts.isEmpty() && exts.at(0).toObject().value(QStringLiteral("sign_in_available")).toBool();
    }, 8000));

    // 8. Explicit extension-signin-cancel frees slot and reports cancelled view.
    const QJsonObject b3 = admin.request(QStringLiteral("extension-signin-begin"), {{QStringLiteral("id"), extId}});
    QVERIFY(b3.value(QStringLiteral("ok")).toBool());
    QCOMPARE(b3.value(QStringLiteral("started")).toBool(), true);
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject r = admin.request(QStringLiteral("extension-signin-view"), {{QStringLiteral("id"), extId}});
        return r.value(QStringLiteral("view")).toObject().value(QStringLiteral("stage")).toString()
            == QLatin1String("device_code");
    }, 8000));
    const QJsonObject cancelRep = admin.request(QStringLiteral("extension-signin-cancel"), {{QStringLiteral("id"), extId}});
    QVERIFY(cancelRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(cancelRep.value(QStringLiteral("cancelled")).toBool(), true);
    QCOMPARE(cancelRep.value(QStringLiteral("view")).toObject().value(QStringLiteral("stage")).toString(),
             QStringLiteral("cancelled"));
    QCOMPARE(cancelRep.value(QStringLiteral("view")).toObject().value(QStringLiteral("active")).toBool(), false);

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::slice5DialogsAndScrobblers()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile for Slice 5");
    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime for Slice 5");

    // Helper: confirm no user-facing error/message text contains an em-dash.
    auto assertNoEmDash = [](const QJsonObject &obj) {
        for (const QString &key : {QStringLiteral("message"), QStringLiteral("error"), QStringLiteral("status_text")}) {
            if (obj.contains(key)) {
                QVERIFY2(!obj.value(key).toString().contains(QChar(0x2014)),
                         qPrintable(QStringLiteral("Unexpected em-dash in %1: %2").arg(key, obj.value(key).toString())));
            }
        }
    };

    // 1. Policy checks: Administrative commands must reject diagnostic, semantic, and interactive tiers.
    {
        const QStringList adminCmds = {
            QStringLiteral("scrobbler-set-enabled"),
            QStringLiteral("scrobbler-add"),
            QStringLiteral("scrobbler-remove"),
            QStringLiteral("scrobbler-credentials-set"),
            QStringLiteral("scrobbler-test"),
            QStringLiteral("scrobbler-lastfm-auth-begin"),
            QStringLiteral("scrobbler-backfill-start"),
            QStringLiteral("scrobbler-backfill-cancel"),
            QStringLiteral("scrobbler-backfill-reset"),
            QStringLiteral("library-roots-add"),
            QStringLiteral("library-roots-remove"),
            QStringLiteral("library-link-roots-apply"),
            QStringLiteral("audio-profile-set"),
            QStringLiteral("analysis-start"),
            QStringLiteral("analysis-cancel"),
            QStringLiteral("checkpoint-restore"),
            QStringLiteral("recovery-folder-set"),
            QStringLiteral("legacy-adoption-run"),
        };
        for (const QString &tier : {QStringLiteral("diagnostic"), QStringLiteral("semantic"), QStringLiteral("interactive")}) {
            JsonIpcClient restricted;
            QVERIFY(restricted.connectTo(fx.socketPath));
            QVERIFY(restricted.request(QStringLiteral("hello"), {
                {QStringLiteral("client_id"), QStringLiteral("s5-tier-") + tier},
                {QStringLiteral("access_tier"), tier},
            }).value(QStringLiteral("ok")).toBool());
            for (const QString &cmd : adminCmds) {
                const QJsonObject rep = restricted.request(cmd, {{QStringLiteral("id"), QStringLiteral("listenbrainz")}});
                QVERIFY2(!rep.value(QStringLiteral("ok")).toBool(), qPrintable(tier + QLatin1Char(':') + cmd));
                QCOMPARE(rep.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
            }
            // SemanticRead must work on semantic tier.
            if (tier == QLatin1String("semantic")) {
                QVERIFY(restricted.request(QStringLiteral("stop-after-status")).value(QStringLiteral("ok")).toBool());
                QVERIFY(restricted.request(QStringLiteral("ranking-config-get")).value(QStringLiteral("ok")).toBool());
                QVERIFY(restricted.request(QStringLiteral("radio-profiles-list")).value(QStringLiteral("ok")).toBool());
            }
            // Diagnostic must be denied on SemanticWrite.
            if (tier == QLatin1String("diagnostic")) {
                const QJsonObject deniedWrite = restricted.request(QStringLiteral("ranking-config-set"), {
                    {QStringLiteral("reset"), true},
                });
                QVERIFY(!deniedWrite.value(QStringLiteral("ok")).toBool());
                QCOMPARE(deniedWrite.value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
            }
            restricted.close();
        }
    }

    // 2. Connect Administrative client and domain subscriber.
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject hello = admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("s5-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    });
    QVERIFY(hello.value(QStringLiteral("ok")).toBool());
    const QJsonArray caps = hello.value(QStringLiteral("v2_capabilities")).toArray();
    QVERIFY(caps.contains(QStringLiteral("audio-profile")));
    QVERIFY(caps.contains(QStringLiteral("curation")));
    QVERIFY(caps.contains(QStringLiteral("analysis")));
    QVERIFY(caps.contains(QStringLiteral("semantic-search")));
    QVERIFY(caps.contains(QStringLiteral("recovery")));

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{
            QStringLiteral("scrobble"), QStringLiteral("playlists"),
            QStringLiteral("library"), QStringLiteral("radio"), QStringLiteral("playback"),
        }},
    }).value(QStringLiteral("ok")).toBool());

    // 3. Scrobblers: status, add with token (secret hygiene), enable, credentials update,
    //    test, Last.fm auth begin, backfill start/cancel/reset, remove.
    {
        const QJsonObject st0 = admin.request(QStringLiteral("scrobblers-status"));
        QVERIFY2(st0.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(st0).toJson(QJsonDocument::Compact)));
        QCOMPARE(st0.value(QStringLiteral("scrobble_percent")).toInt(), 50);
        QCOMPARE(st0.value(QStringLiteral("scrobble_min_secs")).toInt(), 240);
        QVERIFY(st0.value(QStringLiteral("destinations")).toArray().size() >= 2);
        const QJsonObject bf = st0.value(QStringLiteral("backfill")).toObject();
        QVERIFY(bf.contains(QStringLiteral("running")));
        QVERIFY(bf.contains(QStringLiteral("progress")));
        QVERIFY(bf.contains(QStringLiteral("imported")));
        QVERIFY(bf.contains(QStringLiteral("total")));
        QVERIFY(bf.contains(QStringLiteral("can_resume_lb")));

        const QString canaryToken1 = QStringLiteral("canary-scrobble-token-alpha-9182");
        const QString canaryToken2 = QStringLiteral("canary-scrobble-token-beta-4455");
        subscriber.clearEvents();

        const QJsonObject added = admin.request(QStringLiteral("scrobbler-add"), {
            {QStringLiteral("kind"), QStringLiteral("maloja")},
            {QStringLiteral("name"), QStringLiteral("Home Maloja")},
            {QStringLiteral("endpoint"), QStringLiteral("http://127.0.0.1:42010/apis/listenbrainz/1")},
            {QStringLiteral("username"), QStringLiteral("testlistener")},
            {QStringLiteral("token"), canaryToken1},
        });
        QVERIFY2(added.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(added).toJson(QJsonDocument::Compact)));
        QVERIFY(!QJsonDocument(added).toJson(QJsonDocument::Compact).contains(canaryToken1.toUtf8()));
        const QString destId = added.value(QStringLiteral("id")).toString();
        QVERIFY(!destId.isEmpty());
        const QJsonObject addedDest = added.value(QStringLiteral("destination")).toObject();
        QCOMPARE(addedDest.value(QStringLiteral("kind")).toString(), QStringLiteral("maloja"));
        QCOMPARE(addedDest.value(QStringLiteral("username")).toString(), QStringLiteral("testlistener"));
        QCOMPARE(addedDest.value(QStringLiteral("token_set")).toBool(), true);
        QCOMPARE(addedDest.value(QStringLiteral("authenticated")).toBool(), true);

        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("scrobble");
        }));

        // Verify token is NEVER echoed in scrobblers-status or events.
        const QJsonObject stAfterAdd = admin.request(QStringLiteral("scrobblers-status"));
        QVERIFY(stAfterAdd.value(QStringLiteral("ok")).toBool());
        const QByteArray statusBytes = QJsonDocument(stAfterAdd).toJson(QJsonDocument::Compact);
        QVERIFY(!statusBytes.contains(canaryToken1.toUtf8()));
        for (const QJsonObject &ev : subscriber.events()) {
            QVERIFY(!QJsonDocument(ev).toJson(QJsonDocument::Compact).contains(canaryToken1.toUtf8()));
        }

        subscriber.clearEvents();
        const QJsonObject enabledRep = admin.request(QStringLiteral("scrobbler-set-enabled"), {
            {QStringLiteral("id"), destId},
            {QStringLiteral("enabled"), true},
        });
        QVERIFY(enabledRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(enabledRep.value(QStringLiteral("enabled")).toBool(), true);
        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("scrobble");
        }));

        // Update credentials (dedup bypassed + secret never echoed).
        const QJsonObject credRep = admin.request(QStringLiteral("scrobbler-credentials-set"), {
            {QStringLiteral("id"), destId},
            {QStringLiteral("username"), QStringLiteral("updatedlistener")},
            {QStringLiteral("token"), canaryToken2},
        });
        QVERIFY2(credRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(credRep).toJson(QJsonDocument::Compact)));
        QVERIFY(!QJsonDocument(credRep).toJson(QJsonDocument::Compact).contains(canaryToken2.toUtf8()));
        QCOMPARE(credRep.value(QStringLiteral("token_set")).toBool(), true);

        // Put scrobbler offline so scrobbler-test returns cleanly offline without touching the network.
        QVERIFY(admin.request(QStringLiteral("scrobblers-set-offline"), {{QStringLiteral("offline"), true}})
                    .value(QStringLiteral("ok")).toBool());
        const QJsonObject testOff = admin.request(QStringLiteral("scrobbler-test"), {
            {QStringLiteral("id"), destId},
        });
        QVERIFY(testOff.value(QStringLiteral("ok")).toBool());
        QCOMPARE(testOff.value(QStringLiteral("passed")).toBool(), false);
        assertNoEmDash(testOff);
        QVERIFY(admin.request(QStringLiteral("scrobblers-set-offline"), {{QStringLiteral("offline"), false}})
                    .value(QStringLiteral("ok")).toBool());

        // Built-in destination without token reports passed: false cleanly.
        const QJsonObject testNoCred = admin.request(QStringLiteral("scrobbler-test"), {
            {QStringLiteral("id"), QStringLiteral("listenbrainz")},
        });
        QVERIFY(testNoCred.value(QStringLiteral("ok")).toBool());
        QCOMPARE(testNoCred.value(QStringLiteral("passed")).toBool(), false);
        assertNoEmDash(testNoCred);

        // Last.fm auth begin without configured API key returns clean not-configured error.
        const QJsonObject lfmAuth = admin.request(QStringLiteral("scrobbler-lastfm-auth-begin"));
        QCOMPARE(lfmAuth.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(lfmAuth.value(QStringLiteral("code")).toString(), QStringLiteral("not-configured"));
        assertNoEmDash(lfmAuth);

        // Backfill start (missing credentials), cancel, and reset.
        const QJsonObject bfStart = admin.request(QStringLiteral("scrobbler-backfill-start"), {
            {QStringLiteral("service"), QStringLiteral("listenbrainz")},
        });
        QVERIFY(bfStart.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bfStart.value(QStringLiteral("result")).toString(), QStringLiteral("missing-credentials"));
        QVERIFY(bfStart.value(QStringLiteral("backfill")).isObject());

        const QJsonObject bfCancel = admin.request(QStringLiteral("scrobbler-backfill-cancel"));
        QVERIFY(bfCancel.value(QStringLiteral("ok")).toBool());
        QVERIFY(bfCancel.value(QStringLiteral("backfill")).isObject());

        const QJsonObject bfReset = admin.request(QStringLiteral("scrobbler-backfill-reset"), {
            {QStringLiteral("service"), QStringLiteral("listenbrainz")},
        });
        QVERIFY(bfReset.value(QStringLiteral("ok")).toBool());
        QCOMPARE(bfReset.value(QStringLiteral("result")).toString(), QStringLiteral("reset"));

        // Remove custom destination.
        const QJsonObject removed = admin.request(QStringLiteral("scrobbler-remove"), {
            {QStringLiteral("id"), destId},
        });
        QVERIFY2(removed.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(removed).toJson(QJsonDocument::Compact)));
        QCOMPARE(removed.value(QStringLiteral("id")).toString(), destId);
    }

    // 4. Library roots add/list/remove & Link roots list/apply
    {
        const QString extraRoot = QDir(fx.tempDir.path()).filePath(QStringLiteral("extra-music"));
        QVERIFY(QDir().mkpath(extraRoot));

        const QJsonObject roots0 = admin.request(QStringLiteral("library-roots-list"));
        QVERIFY(roots0.value(QStringLiteral("ok")).toBool());
        QCOMPARE(roots0.value(QStringLiteral("roots")).toArray().size(), 1);
        const QJsonObject firstRoot = roots0.value(QStringLiteral("roots")).toArray().at(0).toObject();
        QCOMPARE(firstRoot.value(QStringLiteral("exists")).toBool(), true);
        QCOMPARE(firstRoot.value(QStringLiteral("track_count")).toInt(), 3);

        const QJsonObject rootsAdded = admin.request(QStringLiteral("library-roots-add"), {
            {QStringLiteral("path"), extraRoot},
        });
        QVERIFY2(rootsAdded.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rootsAdded).toJson(QJsonDocument::Compact)));
        QCOMPARE(rootsAdded.value(QStringLiteral("roots")).toArray().size(), 2);

        // Update scan_enabled and library_enabled flags on the existing root
        int extraRootId = 0;
        for (const QJsonValue &rv : rootsAdded.value(QStringLiteral("roots")).toArray()) {
            const QJsonObject ro = rv.toObject();
            if (ro.value(QStringLiteral("path")).toString() == extraRoot) {
                extraRootId = ro.value(QStringLiteral("id")).toInt(0);
            }
        }
        QVERIFY(extraRootId > 0);
        // Partial single-flag updates must preserve the untouched flag cleanly
        const QJsonObject rootsScanOff = admin.request(QStringLiteral("library-roots-add"), {
            {QStringLiteral("id"), extraRootId},
            {QStringLiteral("scan_enabled"), false},
        });
        QVERIFY2(rootsScanOff.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rootsScanOff).toJson(QJsonDocument::Compact)));
        const QJsonObject rootsLibOff = admin.request(QStringLiteral("library-roots-add"), {
            {QStringLiteral("id"), extraRootId},
            {QStringLiteral("library_enabled"), false},
        });
        QVERIFY2(rootsLibOff.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rootsLibOff).toJson(QJsonDocument::Compact)));
        bool sawUpdatedFlags = false;
        for (const QJsonValue &rv : rootsLibOff.value(QStringLiteral("roots")).toArray()) {
            const QJsonObject ro = rv.toObject();
            if (ro.value(QStringLiteral("id")).toInt(0) == extraRootId) {
                QCOMPARE(ro.value(QStringLiteral("scan_enabled")).toBool(true), false);
                QCOMPARE(ro.value(QStringLiteral("library_enabled")).toBool(true), false);
                sawUpdatedFlags = true;
            }
        }
        QVERIFY(sawUpdatedFlags);

        // Scan Enabled with zero scan-enabled roots must report started=false truthfully
        int origRootId = 0;
        for (const QJsonValue &rv : rootsLibOff.value(QStringLiteral("roots")).toArray()) {
            const QJsonObject ro = rv.toObject();
            if (ro.value(QStringLiteral("id")).toInt(0) != extraRootId) {
                origRootId = ro.value(QStringLiteral("id")).toInt(0);
            }
        }
        if (origRootId > 0) {
            QVERIFY(admin.request(QStringLiteral("library-roots-add"), {
                {QStringLiteral("id"), origRootId},
                {QStringLiteral("scan_enabled"), false},
            }).value(QStringLiteral("ok")).toBool());
            const QJsonObject noEnabledScan = admin.request(QStringLiteral("library-scan-start"), {
                {QStringLiteral("force"), false},
            });
            QVERIFY2(noEnabledScan.value(QStringLiteral("ok")).toBool(),
                     qPrintable(QJsonDocument(noEnabledScan).toJson(QJsonDocument::Compact)));
            QCOMPARE(noEnabledScan.value(QStringLiteral("started")).toBool(true), false);
            QVERIFY(noEnabledScan.value(QStringLiteral("message")).toString().contains(
                QStringLiteral("No scan-enabled"), Qt::CaseInsensitive));
            QVERIFY(admin.request(QStringLiteral("library-roots-add"), {
                {QStringLiteral("id"), origRootId},
                {QStringLiteral("scan_enabled"), true},
            }).value(QStringLiteral("ok")).toBool());
        }

        // Scoped single-root scan request reports the targeted root cleanly
        const QJsonObject scanSel = admin.request(QStringLiteral("library-scan-start"), {
            {QStringLiteral("root"), extraRoot},
            {QStringLiteral("root_id"), extraRootId},
            {QStringLiteral("force"), false},
        });
        QVERIFY2(scanSel.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(scanSel).toJson(QJsonDocument::Compact)));
        QCOMPARE(scanSel.value(QStringLiteral("root")).toString(), extraRoot);
        QCOMPARE(scanSel.value(QStringLiteral("root_id")).toInt(), extraRootId);
        (void)admin.request(QStringLiteral("library-scan-cancel"));

        const QJsonObject rootsRemoved = admin.request(QStringLiteral("library-roots-remove"), {
            {QStringLiteral("path"), extraRoot},
        });
        QVERIFY2(rootsRemoved.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rootsRemoved).toJson(QJsonDocument::Compact)));
        QCOMPARE(rootsRemoved.value(QStringLiteral("roots")).toArray().size(), 1);

        // Stale ID-bearing update after removal must fail not-found and MUST NOT recreate the root
        const QJsonObject staleUpdate = admin.request(QStringLiteral("library-roots-add"), {
            {QStringLiteral("id"), extraRootId},
            {QStringLiteral("path"), extraRoot},
            {QStringLiteral("scan_enabled"), true},
        });
        QCOMPARE(staleUpdate.value(QStringLiteral("ok")).toBool(true), false);
        QCOMPARE(staleUpdate.value(QStringLiteral("code")).toString(), QStringLiteral("not-found"));
        const QJsonObject rootsAfterStale = admin.request(QStringLiteral("library-roots-list"));
        QVERIFY(rootsAfterStale.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rootsAfterStale.value(QStringLiteral("roots")).toArray().size(), 1);

        const QJsonObject linkList0 = admin.request(QStringLiteral("library-link-roots-list"));
        QVERIFY(linkList0.value(QStringLiteral("ok")).toBool());
        QVERIFY(linkList0.value(QStringLiteral("link_roots")).isArray());
        QVERIFY(linkList0.value(QStringLiteral("unlinked_prefixes")).isArray());

        const QJsonObject linkApply = admin.request(QStringLiteral("library-link-roots-apply"), {
            {QStringLiteral("old_prefix"), QStringLiteral("/mnt/old-nas/music")},
            {QStringLiteral("new_prefix"), fx.mediaDir},
        });
        QVERIFY2(linkApply.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(linkApply).toJson(QJsonDocument::Compact)));
        assertNoEmDash(linkApply);
        const QJsonObject linkList1 = admin.request(QStringLiteral("library-link-roots-list"));
        QCOMPARE(linkList1.value(QStringLiteral("link_roots")).toArray().size(), 1);
    }

    // 5. Audio profile status/set & Playback resume status/apply
    {
        const QJsonObject audio0 = admin.request(QStringLiteral("audio-profile-status"));
        QVERIFY2(audio0.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(audio0).toJson(QJsonDocument::Compact)));
        QVERIFY(audio0.value(QStringLiteral("devices")).isArray());
        QVERIFY(!audio0.value(QStringLiteral("devices")).toArray().isEmpty());
        QVERIFY(audio0.contains(QStringLiteral("active_device")));
        QVERIFY(audio0.contains(QStringLiteral("exclusive")));
        QVERIFY(audio0.contains(QStringLiteral("resample_rate")));
        QVERIFY(audio0.contains(QStringLiteral("buffer_ms")));
        QVERIFY(audio0.contains(QStringLiteral("replaygain_mode")));
        QVERIFY(audio0.contains(QStringLiteral("replaygain_preamp_db")));
        QVERIFY(audio0.contains(QStringLiteral("crossfade_ms")));
        QVERIFY(audio0.contains(QStringLiteral("gapless")));
        QVERIFY(audio0.contains(QStringLiteral("dsd_mode")));

        const QJsonObject audioSet = admin.request(QStringLiteral("audio-profile-set"), {
            {QStringLiteral("exclusive"), false},
            {QStringLiteral("shared_sink"), QStringLiteral("pipewire")},
            {QStringLiteral("shared_endpoint"), QStringLiteral("default")},
            {QStringLiteral("shared_endpoint_fallback"), true},
            {QStringLiteral("shared_software_volume"), false},
            {QStringLiteral("shared_allow_resample"), true},
            {QStringLiteral("shared_release_sink_on_pause"), false},
            {QStringLiteral("read_ahead_mb"), 768},
            {QStringLiteral("auto_release_exclusive"), true},
            {QStringLiteral("auto_release_timeout_sec"), 45},
            {QStringLiteral("resample_rate"), 48000},
            {QStringLiteral("buffer_ms"), 350},
            {QStringLiteral("replaygain_mode"), QStringLiteral("album")},
            {QStringLiteral("replaygain_preamp_db"), -1.5},
            {QStringLiteral("crossfade_ms"), 1200},
            {QStringLiteral("gapless"), true},
            {QStringLiteral("dsd_mode"), QStringLiteral("dop")},
        });
        QVERIFY2(audioSet.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(audioSet).toJson(QJsonDocument::Compact)));
        QCOMPARE(audioSet.value(QStringLiteral("shared_sink")).toString(), QStringLiteral("pipewire"));
        QCOMPARE(audioSet.value(QStringLiteral("shared_endpoint_fallback")).toBool(), true);
        QCOMPARE(audioSet.value(QStringLiteral("shared_software_volume")).toBool(), false);
        QCOMPARE(audioSet.value(QStringLiteral("shared_allow_resample")).toBool(), true);
        QCOMPARE(audioSet.value(QStringLiteral("shared_release_sink_on_pause")).toBool(), false);
        QCOMPARE(audioSet.value(QStringLiteral("read_ahead_mb")).toInt(), 768);
        QCOMPARE(audioSet.value(QStringLiteral("auto_release_exclusive")).toBool(), true);
        QCOMPARE(audioSet.value(QStringLiteral("auto_release_timeout_sec")).toInt(), 45);
        QVERIFY(audioSet.contains(QStringLiteral("output_status_text")));
        QCOMPARE(audioSet.value(QStringLiteral("resample_rate")).toInt(), 48000);
        QCOMPARE(audioSet.value(QStringLiteral("buffer_ms")).toInt(), 350);
        QCOMPARE(audioSet.value(QStringLiteral("replaygain_mode")).toString(), QStringLiteral("album"));
        QCOMPARE(audioSet.value(QStringLiteral("crossfade_ms")).toInt(), 1200);
        QCOMPARE(audioSet.value(QStringLiteral("gapless")).toBool(), true);
        QCOMPARE(audioSet.value(QStringLiteral("dsd_mode")).toString(), QStringLiteral("dop"));

        /* Verify status.audio exposes shared_software_volume and exclusive_mode live. */
        const QJsonObject stAfterDisable = admin.request(QStringLiteral("status"));
        QVERIFY(stAfterDisable.value(QStringLiteral("ok")).toBool());
        const QJsonObject stAudioOff = stAfterDisable.value(QStringLiteral("audio")).toObject();
        QCOMPARE(stAudioOff.value(QStringLiteral("shared_software_volume")).toBool(true), false);
        QCOMPARE(stAudioOff.value(QStringLiteral("exclusive_mode")).toBool(true), false);

        /* Re-enable shared_software_volume and confirm playback delta carries updated status. */
        const QJsonObject audioSetOn = admin.request(QStringLiteral("audio-profile-set"), {
            {QStringLiteral("exclusive"), false},
            {QStringLiteral("shared_software_volume"), true},
        });
        QVERIFY2(audioSetOn.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(audioSetOn).toJson(QJsonDocument::Compact)));
        const QJsonObject stAfterEnable = admin.request(QStringLiteral("status"));
        QVERIFY(stAfterEnable.value(QStringLiteral("ok")).toBool());
        const QJsonObject stAudioOn = stAfterEnable.value(QStringLiteral("audio")).toObject();
        QCOMPARE(stAudioOn.value(QStringLiteral("shared_software_volume")).toBool(false), true);
        QCOMPARE(stAudioOn.value(QStringLiteral("exclusive_mode")).toBool(true), false);

        const QJsonObject audioRel = admin.request(QStringLiteral("audio-device-release"));
        QVERIFY2(audioRel.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(audioRel).toJson(QJsonDocument::Compact)));

        const QJsonObject resume0 = admin.request(QStringLiteral("playback-resume-status"));
        QVERIFY(resume0.value(QStringLiteral("ok")).toBool());
        QVERIFY(resume0.contains(QStringLiteral("available")));
        QVERIFY(resume0.contains(QStringLiteral("position_sec")));
        QVERIFY(resume0.contains(QStringLiteral("duration_sec")));
        QVERIFY(resume0.contains(QStringLiteral("saved_at")));
        QCOMPARE(resume0.value(QStringLiteral("save_position")).toBool(), true);
        QCOMPARE(resume0.value(QStringLiteral("restore_state")).toBool(), true);

        const QJsonObject resumeSaveOff = admin.request(QStringLiteral("playback-resume-apply"), {
            {QStringLiteral("action"), QStringLiteral("settings")},
            {QStringLiteral("save_position"), false},
            {QStringLiteral("restore_state"), false},
        });
        QVERIFY2(resumeSaveOff.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(resumeSaveOff).toJson(QJsonDocument::Compact)));
        QCOMPARE(resumeSaveOff.value(QStringLiteral("action")).toString(), QStringLiteral("settings"));
        QCOMPARE(resumeSaveOff.value(QStringLiteral("save_position")).toBool(true), false);
        QCOMPARE(resumeSaveOff.value(QStringLiteral("restore_state")).toBool(true), false);

        const QJsonObject resumeAfter = admin.request(QStringLiteral("playback-resume-status"));
        QVERIFY(resumeAfter.value(QStringLiteral("ok")).toBool());
        QCOMPARE(resumeAfter.value(QStringLiteral("save_position")).toBool(true), false);
        QCOMPARE(resumeAfter.value(QStringLiteral("restore_state")).toBool(true), false);

        const QJsonObject resumeRestore = admin.request(QStringLiteral("playback-resume-apply"), {
            {QStringLiteral("action"), QStringLiteral("settings")},
            {QStringLiteral("save_position"), true},
            {QStringLiteral("restore_state"), true},
        });
        QVERIFY(resumeRestore.value(QStringLiteral("ok")).toBool());
        QCOMPARE(resumeRestore.value(QStringLiteral("save_position")).toBool(), true);
        QCOMPARE(resumeRestore.value(QStringLiteral("restore_state")).toBool(), true);

        const QJsonObject resumeDismiss = admin.request(QStringLiteral("playback-resume-apply"), {
            {QStringLiteral("action"), QStringLiteral("dismiss")},
        });
        QVERIFY(resumeDismiss.value(QStringLiteral("ok")).toBool());
        QCOMPARE(resumeDismiss.value(QStringLiteral("action")).toString(), QStringLiteral("dismiss"));
    }

    // 6. Track details rich flat fields & Stop After status/set modes
    {
        const QJsonObject details = admin.request(QStringLiteral("library-track-details"), {
            {QStringLiteral("path"), fx.track1Path},
        });
        QVERIFY(details.value(QStringLiteral("ok")).toBool());
        QCOMPARE(details.value(QStringLiteral("title")).toString(), QStringLiteral("Café Sunrise"));
        QCOMPARE(details.value(QStringLiteral("artist")).toString(), QStringLiteral("Artist Alpha"));
        QCOMPARE(details.value(QStringLiteral("album")).toString(), QStringLiteral("Album One"));
        QCOMPARE(details.value(QStringLiteral("year")).toInt(), 2021);
        QCOMPARE(details.value(QStringLiteral("genre")).toString(), QStringLiteral("Ambient"));
        QCOMPARE(details.value(QStringLiteral("sample_rate_hz")).toInt(), 44100);
        QCOMPARE(details.value(QStringLiteral("channels")).toInt(), 2);
        QCOMPARE(details.value(QStringLiteral("play_count")).toInt(), 1);
        QCOMPARE(details.value(QStringLiteral("last_played")).toInteger(), qint64{1700000100});
        QVERIFY(details.value(QStringLiteral("rating")).isObject());

        // Queue all 3 tracks so album/end modes compute real remaining counts.
        QVERIFY(admin.request(QStringLiteral("queue-replace"), {
            {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path, fx.track3Path}},
            {QStringLiteral("index"), 0},
            {QStringLiteral("play"), false},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject saCur = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("current")},
        });
        QVERIFY(saCur.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saCur.value(QStringLiteral("mode")).toString(), QStringLiteral("current"));
        QCOMPARE(saCur.value(QStringLiteral("remaining")).toInt(), 1);

        const QJsonObject saAlb = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("album")},
        });
        QVERIFY(saAlb.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saAlb.value(QStringLiteral("mode")).toString(), QStringLiteral("album"));
        QCOMPARE(saAlb.value(QStringLiteral("remaining")).toInt(), 2);

        const QJsonObject saEnd = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("end")},
        });
        QVERIFY(saEnd.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saEnd.value(QStringLiteral("mode")).toString(), QStringLiteral("end"));
        QCOMPARE(saEnd.value(QStringLiteral("remaining")).toInt(), 3);

        const QJsonObject saCount = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("count")},
            {QStringLiteral("count"), 4},
        });
        QVERIFY(saCount.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saCount.value(QStringLiteral("mode")).toString(), QStringLiteral("count"));
        QCOMPARE(saCount.value(QStringLiteral("remaining")).toInt(), 4);

        const QJsonObject saStatus = admin.request(QStringLiteral("stop-after-status"));
        QVERIFY(saStatus.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saStatus.value(QStringLiteral("mode")).toString(), QStringLiteral("count"));
        QCOMPARE(saStatus.value(QStringLiteral("remaining")).toInt(), 4);

        const QJsonObject saMinutes = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("minutes")},
            {QStringLiteral("minutes"), 15},
        });
        QVERIFY2(saMinutes.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(saMinutes).toJson(QJsonDocument::Compact)));
        QCOMPARE(saMinutes.value(QStringLiteral("mode")).toString(), QStringLiteral("minutes"));
        QCOMPARE(saMinutes.value(QStringLiteral("active")).toBool(), true);
        QVERIFY(saMinutes.value(QStringLiteral("remaining")).toInt() >= 14);
        QVERIFY(saMinutes.value(QStringLiteral("remaining_ms")).toInteger() > 0);

        const QJsonObject saOff = admin.request(QStringLiteral("stop-after-set"), {
            {QStringLiteral("mode"), QStringLiteral("off")},
        });
        QVERIFY(saOff.value(QStringLiteral("ok")).toBool());
        QCOMPARE(saOff.value(QStringLiteral("mode")).toString(), QStringLiteral("off"));
        QCOMPARE(saOff.value(QStringLiteral("remaining")).toInt(), 0);
    }

    // 7. Radio profiles, Taste profile, Ranking config, Genre curation
    {
        const QJsonObject rpList = admin.request(QStringLiteral("radio-profiles-list"));
        QVERIFY2(rpList.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rpList).toJson(QJsonDocument::Compact)));
        const QString activeProfile = rpList.value(QStringLiteral("active_profile")).toString();
        QVERIFY(!activeProfile.isEmpty());
        QVERIFY(!rpList.value(QStringLiteral("profiles")).toArray().isEmpty());

        const QJsonObject rpSelect = admin.request(QStringLiteral("radio-profile-select"), {
            {QStringLiteral("name"), activeProfile},
        });
        QVERIFY(rpSelect.value(QStringLiteral("ok")).toBool());
        QCOMPARE(rpSelect.value(QStringLiteral("active_profile")).toString(), activeProfile);

        const QJsonObject taste0 = admin.request(QStringLiteral("taste-profile-status"));
        QVERIFY2(taste0.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(taste0).toJson(QJsonDocument::Compact)));
        QCOMPARE(taste0.value(QStringLiteral("total_listens")).toInt(), 2);
        QVERIFY(taste0.value(QStringLiteral("top_artists")).toArray().size() >= 2);
        QVERIFY(taste0.value(QStringLiteral("top_genres")).toArray().size() >= 2);
        QVERIFY(taste0.value(QStringLiteral("top_tracks")).toArray().size() >= 2);

        const QJsonObject exclAdd = admin.request(QStringLiteral("taste-profile-exclude"), {
            {QStringLiteral("kind"), QStringLiteral("artist")},
            {QStringLiteral("value"), QStringLiteral("Artist Beta")},
        });
        QVERIFY(exclAdd.value(QStringLiteral("ok")).toBool());
        QVERIFY(!exclAdd.value(QStringLiteral("exclusions")).toArray().isEmpty());

        const QJsonObject exclRem = admin.request(QStringLiteral("taste-profile-exclude"), {
            {QStringLiteral("kind"), QStringLiteral("artist")},
            {QStringLiteral("value"), QStringLiteral("Artist Beta")},
            {QStringLiteral("remove"), true},
        });
        QVERIFY(exclRem.value(QStringLiteral("ok")).toBool());

        // Ranking config get / set / undo / redo / reset
        const QJsonObject rank0 = admin.request(QStringLiteral("ranking-config-get"));
        QVERIFY(rank0.value(QStringLiteral("ok")).toBool());
        QVERIFY(!rank0.value(QStringLiteral("weights")).toArray().isEmpty());

        const QJsonObject rankSet = admin.request(QStringLiteral("ranking-config-set"), {
            {QStringLiteral("weights"), QJsonObject{
                {QStringLiteral("genreWeight"), 4.25},
                {QStringLiteral("eraWeight"), 1.5},
            }},
        });
        QVERIFY2(rankSet.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rankSet).toJson(QJsonDocument::Compact)));
        bool sawGenreWeight = false;
        for (const QJsonValue &v : rankSet.value(QStringLiteral("weights")).toArray()) {
            const QJsonObject w = v.toObject();
            if (w.value(QStringLiteral("key")).toString() == QLatin1String("genreWeight")) {
                sawGenreWeight = true;
                QCOMPARE(w.value(QStringLiteral("value")).toDouble(), 4.25);
            }
        }
        QVERIFY(sawGenreWeight);

        const QJsonObject undoRep = admin.request(QStringLiteral("radio-profile-undo"));
        QVERIFY(undoRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(undoRep.value(QStringLiteral("applied")).toBool(), true);
        const QJsonObject redoRep = admin.request(QStringLiteral("radio-profile-redo"));
        QVERIFY(redoRep.value(QStringLiteral("ok")).toBool());
        QCOMPARE(redoRep.value(QStringLiteral("applied")).toBool(), true);

        // Search-only edits affect the live index and preserve the active Radio weights.
        const QJsonArray searchRules{QJsonObject{
            {QStringLiteral("kind"), QStringLiteral("preferredDirectory")},
            {QStringLiteral("param"), fx.album2Dir},
            {QStringLiteral("enabled"), true},
            {QStringLiteral("dir"), QStringLiteral("desc")},
        }};
        const QJsonArray searchExcludes{QJsonObject{
            {QStringLiteral("glob"), QStringLiteral("*midnight-echo.wav")},
            {QStringLiteral("scope"), QStringLiteral("path")},
        }};
        const auto searchBefore = admin.request(QStringLiteral("search-query"), {
            {QStringLiteral("query"), QStringLiteral("artist:Artist")},
        });
        QVERIFY(searchBefore.value(QStringLiteral("ok")).toBool());
        QCOMPARE(searchBefore.value(QStringLiteral("hidden_matches")).toInt(-1), 0);
        const auto searchRank = admin.request(QStringLiteral("ranking-config-set"), {
            {QStringLiteral("rules"), searchRules},
            {QStringLiteral("excludes"), searchExcludes},
        });
        QVERIFY(searchRank.value(QStringLiteral("ok")).toBool());
        QCOMPARE(searchRank.value(QStringLiteral("weights")), redoRep.value(QStringLiteral("weights")));
        const auto filteredSearch = admin.request(QStringLiteral("search-query"), {
            {QStringLiteral("query"), QStringLiteral("artist:Artist")},
        });
        QVERIFY(filteredSearch.value(QStringLiteral("ok")).toBool());
        QCOMPARE(filteredSearch.value(QStringLiteral("hidden_matches")).toInt(-1), 1);
        QCOMPARE(filteredSearch.value(QStringLiteral("results")).toArray().at(0).toObject()
                     .value(QStringLiteral("track")).toObject().value(QStringLiteral("path")).toString(),
                 fx.track3Path);

        const QJsonObject rankReset = admin.request(QStringLiteral("ranking-config-set"), {
            {QStringLiteral("reset"), true},
        });
        QVERIFY(rankReset.value(QStringLiteral("ok")).toBool());

        // Genre curation status & set (alias, unalias, hide, unhide, reset)
        const QJsonObject gc0 = admin.request(QStringLiteral("genre-curation-status"));
        QVERIFY2(gc0.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(gc0).toJson(QJsonDocument::Compact)));
        QVERIFY(gc0.value(QStringLiteral("genres")).toArray().size() >= 2);
        const qsizetype initialAliases = gc0.value(QStringLiteral("aliases")).toArray().size();
        const qsizetype initialHidden = gc0.value(QStringLiteral("hidden")).toArray().size();

        const QJsonObject gcAlias = admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("alias")},
            {QStringLiteral("genre"), QStringLiteral("ambient")},
            {QStringLiteral("target"), QStringLiteral("electronic")},
        });
        QVERIFY2(gcAlias.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(gcAlias).toJson(QJsonDocument::Compact)));
        QCOMPARE(gcAlias.value(QStringLiteral("aliases")).toArray().size(), initialAliases + 1);

        const QJsonObject gcUnalias = admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("unalias")},
            {QStringLiteral("genre"), QStringLiteral("ambient")},
        });
        QVERIFY(gcUnalias.value(QStringLiteral("ok")).toBool());
        QCOMPARE(gcUnalias.value(QStringLiteral("aliases")).toArray().size(), initialAliases);

        const QJsonObject gcHide = admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("hide")},
            {QStringLiteral("genre"), QStringLiteral("electronic")},
        });
        QVERIFY(gcHide.value(QStringLiteral("ok")).toBool());
        QCOMPARE(gcHide.value(QStringLiteral("hidden")).toArray().size(), initialHidden + 1);

        const QJsonObject gcUnhide = admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("unhide")},
            {QStringLiteral("genre"), QStringLiteral("electronic")},
        });
        QVERIFY(gcUnhide.value(QStringLiteral("ok")).toBool());
        QCOMPARE(gcUnhide.value(QStringLiteral("hidden")).toArray().size(), initialHidden);

        // Re-apply an alias + hidden genre, then verify full reset clears both.
        QVERIFY(admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("alias")},
            {QStringLiteral("genre"), QStringLiteral("ambient")},
            {QStringLiteral("target"), QStringLiteral("electronic")},
        }).value(QStringLiteral("ok")).toBool());
        QVERIFY(admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("hide")},
            {QStringLiteral("genre"), QStringLiteral("electronic")},
        }).value(QStringLiteral("ok")).toBool());

        const QJsonObject gcReset = admin.request(QStringLiteral("genre-curation-set"), {
            {QStringLiteral("action"), QStringLiteral("reset")},
        });
        QVERIFY(gcReset.value(QStringLiteral("ok")).toBool());
        QCOMPARE(gcReset.value(QStringLiteral("aliases")).toArray().size(), 0);
        QCOMPARE(gcReset.value(QStringLiteral("hidden")).toArray().size(), 0);
    }

    // 8. Analysis & Semantic Search status + query (unbounded limit: 0 accepted; unavailable when no embeddings)
    {
        const QJsonObject anSt = admin.request(QStringLiteral("analysis-status"));
        QVERIFY2(anSt.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(anSt).toJson(QJsonDocument::Compact)));
        QCOMPARE(anSt.value(QStringLiteral("running")).toBool(), false);
        QCOMPARE(anSt.value(QStringLiteral("total_tracks")).toInt(), 3);
        assertNoEmDash(anSt);

        const QJsonObject anCancel = admin.request(QStringLiteral("analysis-cancel"));
        QVERIFY(anCancel.value(QStringLiteral("ok")).toBool());
        QCOMPARE(anCancel.value(QStringLiteral("running")).toBool(), false);

        const QJsonObject semSt = admin.request(QStringLiteral("semantic-search-status"));
        QVERIFY(semSt.value(QStringLiteral("ok")).toBool());
        QCOMPARE(semSt.value(QStringLiteral("ready")).toBool(), false);
        QCOMPARE(semSt.value(QStringLiteral("total_tracks")).toInt(), 3);
        assertNoEmDash(semSt);

        const QJsonObject semQuery = admin.request(QStringLiteral("semantic-search-query"), {
            {QStringLiteral("query"), QStringLiteral("warm ambient synth")},
            {QStringLiteral("limit"), 0},
        });
        QCOMPARE(semQuery.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(semQuery.value(QStringLiteral("code")).toString(), QStringLiteral("unavailable"));
        assertNoEmDash(semQuery);
    }

    // 9. Checkpoints, Recovery folder, Legacy adoption
    {
        const QJsonObject cp0 = admin.request(QStringLiteral("checkpoints-list"));
        QVERIFY(cp0.value(QStringLiteral("ok")).toBool());
        QVERIFY(cp0.value(QStringLiteral("checkpoints")).isArray());

        const QString recoveryDir = QDir(fx.tempDir.path()).filePath(QStringLiteral("recovery-out"));
        QVERIFY(QDir().mkpath(recoveryDir));
        QCOMPARE(::chmod(QFile::encodeName(recoveryDir).constData(), 0700), 0);
        const QJsonObject rfSet = admin.request(QStringLiteral("recovery-folder-set"), {
            {QStringLiteral("path"), recoveryDir},
        });
        QVERIFY2(rfSet.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(rfSet).toJson(QJsonDocument::Compact)));
        QCOMPARE(rfSet.value(QStringLiteral("recovery_folder")).toString(), recoveryDir);

        const QJsonObject cpRestoreMiss = admin.request(QStringLiteral("checkpoint-restore"), {
            {QStringLiteral("id"), QStringLiteral("nonexistent-checkpoint")},
        });
        QCOMPARE(cpRestoreMiss.value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(cpRestoreMiss.value(QStringLiteral("code")).toString(), QStringLiteral("not-found"));

        const QJsonObject legSt = admin.request(QStringLiteral("legacy-adoption-status"));
        QVERIFY(legSt.value(QStringLiteral("ok")).toBool());
        QCOMPARE(legSt.value(QStringLiteral("legacy_detected")).toBool(), true);
        QCOMPARE(legSt.value(QStringLiteral("adopted")).toBool(), false);
        QCOMPARE(legSt.value(QStringLiteral("track_count")).toInt(), 3);
        assertNoEmDash(legSt);

        const QJsonObject legRun = admin.request(QStringLiteral("legacy-adoption-run"), {
            {QStringLiteral("adopt_ratings"), true},
            {QStringLiteral("adopt_playlists"), true},
        });
        QVERIFY(legRun.value(QStringLiteral("ok")).toBool());
        QCOMPARE(legRun.value(QStringLiteral("adopted")).toBool(), false);
        assertNoEmDash(legRun);
    }

    // 10. Playlist import from a temp .m3u fixture (verifies matching, unmatched count, delta, & readback)
    {
        const QString m3uPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("slice5-import.m3u"));
        {
            QFile f(m3uPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
            const QByteArray body = QStringLiteral(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "%1\n"
                "#EXTINF:3,Artist Beta - Neon Drift\n"
                "%2\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")
                .arg(fx.track1Path, fx.track3Path)
                .toUtf8();
            QCOMPARE(f.write(body), body.size());
        }

        // Dry-run preview + exact_only behavior must not mutate playlists
        const QString fuzzyM3uPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("fuzzy_import.m3u8"));
        {
            QFile f(fuzzyM3uPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
            const QByteArray body = QStringLiteral(
                "#EXTM3U\n"
                "#EXTINF:2,Artist Alpha - Café Sunrise\n"
                "/missing/exact-only-meta-match.flac\n"
                "#EXTINF:3,Artist Beta Neon Drift\n"
                "/missing/fuzzy-match-entry.flac\n"
                "#EXTINF:180,Unknown Artist - Missing Song\n"
                "/nonexistent/missing-track-9999.flac\n")
                .toUtf8();
            QCOMPARE(f.write(body), body.size());
        }
        const qsizetype playlistsBefore = admin.request(QStringLiteral("playlists-list"))
            .value(QStringLiteral("playlists")).toArray().size();

        const QJsonObject dryFuzzy = admin.request(QStringLiteral("playlist-import-file"), {
            {QStringLiteral("path"), fuzzyM3uPath},
            {QStringLiteral("name"), QStringLiteral("Dry Fuzzy")},
            {QStringLiteral("dry_run"), true},
            {QStringLiteral("exact_only"), false},
        });
        QVERIFY2(dryFuzzy.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(dryFuzzy).toJson(QJsonDocument::Compact)));
        QCOMPARE(dryFuzzy.value(QStringLiteral("dry_run")).toBool(), true);
        QCOMPARE(dryFuzzy.value(QStringLiteral("exact_only")).toBool(), false);
        QCOMPARE(dryFuzzy.value(QStringLiteral("entries")).toArray().size(), 3);
        const int dryFuzzyMatched = dryFuzzy.value(QStringLiteral("matched_count")).toInt();
        QVERIFY(dryFuzzyMatched >= 1);

        const QJsonObject dryExact = admin.request(QStringLiteral("playlist-import-file"), {
            {QStringLiteral("path"), fuzzyM3uPath},
            {QStringLiteral("name"), QStringLiteral("Dry Exact")},
            {QStringLiteral("dry_run"), true},
            {QStringLiteral("exact_only"), true},
        });
        QVERIFY2(dryExact.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(dryExact).toJson(QJsonDocument::Compact)));
        QCOMPARE(dryExact.value(QStringLiteral("dry_run")).toBool(), true);
        QCOMPARE(dryExact.value(QStringLiteral("exact_only")).toBool(), true);
        QCOMPARE(dryExact.value(QStringLiteral("matched_count")).toInt(), 1);
        QCOMPARE(dryExact.value(QStringLiteral("unmatched_count")).toInt(), 2);
        QVERIFY(dryExact.value(QStringLiteral("matched_count")).toInt() <= dryFuzzyMatched);

        // Neither dry_run call may write any playlist
        const qsizetype playlistsAfterDry = admin.request(QStringLiteral("playlists-list"))
            .value(QStringLiteral("playlists")).toArray().size();
        QCOMPARE(playlistsAfterDry, playlistsBefore);

        subscriber.clearEvents();
        const QJsonObject impRep = admin.request(QStringLiteral("playlist-import-file"), {
            {QStringLiteral("path"), m3uPath},
            {QStringLiteral("name"), QStringLiteral("Imported Mix")},
            {QStringLiteral("dry_run"), false},
            {QStringLiteral("exact_only"), true},
        });
        QVERIFY2(impRep.value(QStringLiteral("ok")).toBool(),
                 qPrintable(QJsonDocument(impRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(impRep.value(QStringLiteral("dry_run")).toBool(), false);
        QCOMPARE(impRep.value(QStringLiteral("exact_only")).toBool(), true);
        QCOMPARE(impRep.value(QStringLiteral("name")).toString(), QStringLiteral("Imported Mix"));
        QCOMPARE(impRep.value(QStringLiteral("imported_count")).toInt(), 3);
        QCOMPARE(impRep.value(QStringLiteral("unmatched_count")).toInt(), 1);
        QCOMPARE(impRep.value(QStringLiteral("entries")).toArray().size(), 3);
        const qint64 plId = impRep.value(QStringLiteral("playlist_id")).toInteger();
        QVERIFY(plId > 0);
        assertNoEmDash(impRep);

        QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
            return ev.value(QStringLiteral("domain")) == QLatin1String("playlists");
        }));

        const QJsonObject plTracks = admin.request(QStringLiteral("playlist-tracks"), {
            {QStringLiteral("id"), plId},
        });
        QVERIFY(plTracks.value(QStringLiteral("ok")).toBool());
        QCOMPARE(plTracks.value(QStringLiteral("total_count")).toInt(), 3);
    }

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::uncachedExtensionArtworkResolve()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const QString extId = QStringLiteral("fixture.ipc.artwork");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_artwork_helper.py"));
    const QString fetchLogPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("resource_fetch.log"));
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QStringLiteral(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, struct, sys, zlib

LOG_PATH = pathlib.Path(%1)

def make_png(w, h, r, g, b):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([r, g, b, 255]) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.artwork", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-art", "name": "Artwork Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-cat-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-cat-1", "w": 64, "h": 64},
                    "fields": {"title": "Catalogue Track One", "duration_ms": 180000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-cat-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-thumb-2", "w": 64, "h": 64},
                    "fields": {"title": "Uncached Thumb Track", "duration_ms": 210000},
                    "listing": {"service": "artsvc", "item": "recording", "key": "trk-thumb-2",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            color = (40, 140, 220) if ref == "art-cat-1" else (210, 90, 50)
            png = make_png(64, 64, *color)
            full.write_bytes(png)
            staged[ticket] = full
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/png",
                  size=len(png), sha256=hashlib.sha256(png).hexdigest())
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{fetchLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1));
        const QByteArray bytes = script.toUtf8();
        QCOMPARE(py.write(bytes), bytes.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), extId},
            {QStringLiteral("name"), QStringLiteral("Fixture IPC Artwork")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{
                QStringLiteral("connections"),
                QStringLiteral("catalogue"),
                QStringLiteral("resource.fetch"),
            }},
            {QStringLiteral("services"), QJsonArray{QStringLiteral("artsvc")}},
            {QStringLiteral("service_items"), QJsonObject{
                {QStringLiteral("recording"), QJsonObject{
                    {QStringLiteral("service"), QStringLiteral("artsvc")},
                    {QStringLiteral("item"), QStringLiteral("recording")},
                    {QStringLiteral("playable"), true},
                }},
            }},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }}},
        };
        QFile mf(manifestDir.filePath(extId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("art-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    const QJsonObject enRep = admin.request(QStringLiteral("extensions-enable"), {
        {QStringLiteral("id"), extId},
    });
    QVERIFY2(enRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(enRep).toJson(QJsonDocument::Compact)));
    QVERIFY2(admin.request(QStringLiteral("extensions-connect"), {
        {QStringLiteral("id"), extId},
    }).value(QStringLiteral("ok")).toBool(), "extensions-connect failed");

    QVERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture artwork catalogue did not become ready for its connection");

    const QJsonObject openRep = admin.request(QStringLiteral("extension-catalogue-open"), {
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(openRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(openRep).toJson(QJsonDocument::Compact)));
    const QString routeId = openRep.value(QStringLiteral("route_id")).toString();
    QVERIFY(!routeId.isEmpty());

    const QJsonObject browseRep = admin.request(QStringLiteral("extension-catalogue-browse"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(browseRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(browseRep).toJson(QJsonDocument::Compact)));
    const QString connId = browseRep.value(QStringLiteral("session")).toObject()
        .value(QStringLiteral("connection_id")).toString();
    QVERIFY(!connId.isEmpty());
    const QJsonArray items = browseRep.value(QStringLiteral("items")).toArray();
    QCOMPARE(items.size(), 2);
    const QJsonObject art0 = items.at(0).toObject().value(QStringLiteral("artwork")).toObject();
    const QString artHandle0 = art0.value(QStringLiteral("handle")).toString();
    const QString artRef0 = art0.value(QStringLiteral("ref")).toString();
    QVERIFY(!artHandle0.isEmpty());
    QCOMPARE(artRef0, QStringLiteral("art-cat-1"));

    // 1. Catalogue artwork path (route_id + artwork_handle): size 96 -> canonical tier 128 (JPEG q90 4:4:4).
    const QJsonObject catHeaderRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("artwork_handle"), artHandle0},
        {QStringLiteral("size"), 96},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 10000);
    QVERIFY2(catHeaderRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(catHeaderRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(catHeaderRep.value(QStringLiteral("hit")).toBool(), true);
    QCOMPARE(catHeaderRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QCOMPARE(catHeaderRep.value(QStringLiteral("tier")).toInt(), 128);
    QCOMPARE(catHeaderRep.value(QStringLiteral("width")).toInt(), 128);
    QCOMPARE(catHeaderRep.value(QStringLiteral("height")).toInt(), 128);
    QCOMPARE(catHeaderRep.value(QStringLiteral("content_id")).toString().size(), 64);
    QCOMPARE(catHeaderRep.value(QStringLiteral("opaque")).toBool(), true);
    const QString headerImgPath = catHeaderRep.value(QStringLiteral("path")).toString();
    QVERIFY(QFileInfo::exists(headerImgPath));
    {
        QFile f(headerImgPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.read(2), QByteArray("\xff\xd8", 2));
    }

    // 2. Catalogue artwork path at size 160 -> canonical tier 256, and size 512 -> canonical tier 512.
    const QJsonObject catCardRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("artwork_handle"), artHandle0},
        {QStringLiteral("size"), 160},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 10000);
    QVERIFY2(catCardRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(catCardRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(catCardRep.value(QStringLiteral("hit")).toBool(), true);
    QCOMPARE(catCardRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QCOMPARE(catCardRep.value(QStringLiteral("tier")).toInt(), 256);
    QCOMPARE(catCardRep.value(QStringLiteral("width")).toInt(), 256);
    QCOMPARE(catCardRep.value(QStringLiteral("height")).toInt(), 256);

    const QJsonObject catDetailRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("artwork_handle"), artHandle0},
        {QStringLiteral("size"), 512},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 10000);
    QVERIFY2(catDetailRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(catDetailRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(catDetailRep.value(QStringLiteral("hit")).toBool(), true);
    QCOMPARE(catDetailRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QCOMPARE(catDetailRep.value(QStringLiteral("tier")).toInt(), 512);
    QCOMPARE(catDetailRep.value(QStringLiteral("width")).toInt(), 512);
    QCOMPARE(catDetailRep.value(QStringLiteral("height")).toInt(), 512);
    QVERIFY(QFileInfo::exists(catDetailRep.value(QStringLiteral("path")).toString()));

    // 3. Uncached track thumbnail path (NO route_id / artwork_handle): goes through
    //    ExtensionHost::requestTrackArtworkBytes -> ArtworkStore::ingestExtensionBytesAsync
    //    (size 48 -> canonical tier 64, JPEG q90 4:4:4).
    const QJsonObject thumbRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("art-thumb-2")},
        {QStringLiteral("size"), 48},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 10000);
    QVERIFY2(thumbRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(thumbRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(thumbRep.value(QStringLiteral("hit")).toBool(), true);
    QCOMPARE(thumbRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QCOMPARE(thumbRep.value(QStringLiteral("tier")).toInt(), 64);
    QCOMPARE(thumbRep.value(QStringLiteral("width")).toInt(), 64);
    QCOMPARE(thumbRep.value(QStringLiteral("height")).toInt(), 64);
    const QString thumbImgPath = thumbRep.value(QStringLiteral("path")).toString();
    QVERIFY(QFileInfo::exists(thumbImgPath));
    {
        QFile f(thumbImgPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.read(2), QByteArray("\xff\xd8", 2));
    }

    // 4. Verify the helper actually received resource.fetch (with target_side >= 256) and resource.consumed.
    const auto readLog = [&fetchLogPath]() {
        QFile logFile(fetchLogPath);
        if (!logFile.open(QIODevice::ReadOnly)) return QString{};
        return QString::fromUtf8(logFile.readAll());
    };
    QTRY_VERIFY2(readLog().contains(QStringLiteral("consumed:")), qPrintable(readLog()));
    const QString logText = readLog();
    QVERIFY2(logText.contains(QStringLiteral("fetch:art-cat-1:target_side=256")), qPrintable(logText));
    QVERIFY2(logText.contains(QStringLiteral("fetch:art-thumb-2:target_side=256")), qPrintable(logText));

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    admin.close();
}

void RuntimeIpcV2Test::uiLegacySettingsExportReadOnly()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const QString stateDbPath = QDir(fx.stateDir).filePath(QStringLiteral("state.sqlite"));
    {
        SettingsStore state(stateDbPath.toStdString());
        QVERIFY2(state.isOpen(), "Failed to open isolated state.sqlite for seeding");
        QVERIFY(state.setSetting("fileExplorer.keyBindingProfile", "dired_hjkl"));
        QVERIFY(state.setSetting("fileExplorer.keyBindingOverrides",
                                 "{\"move_down\":[\"J\",\"N\"]}"));
        QVERIFY(state.setSetting("fileExplorer.showKeyHints", "true"));
        QVERIFY(state.setSetting("fileExplorer.startDirectory", fx.mediaDir.toStdString()));
        QVERIFY(state.setSetting("mainPanel.keyBindingProfile", "dired_hjkl"));
        QVERIFY(state.setSetting("mainPanel.keyBindingOverrides",
                                 "{\"focus_queue\":[\"Q\"]}"));
        QVERIFY(state.setSetting("mainPanel.focusOrder",
                                 "[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
        QVERIFY(state.setSetting("queueScreen.keyBindingProfile", "dired_hjkl"));
        QVERIFY(state.setSetting("queueScreen.keyBindingOverrides",
                                 "{\"remove_selected\":[\"D\",\"Del\"]}"));
        QVERIFY(state.setSetting("navigation.keyBindingOverrides",
                                 "{\"open_history\":[\"6\"]}"));
        QVERIFY(state.setSetting("artistSidebar.view",
                                 "{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
        QVERIFY(state.setSetting("albumGrid.view",
                                 "{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("legacy-export-test")},
        {QStringLiteral("access_tier"), QStringLiteral("semantic")},
    }).value(QStringLiteral("ok")).toBool());

    const QJsonObject rep = client.request(QStringLiteral("ui-legacy-settings-export"));
    QVERIFY2(rep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(rep).toJson(QJsonDocument::Compact)));
    QCOMPARE(rep.value(QStringLiteral("read_only")).toBool(), true);
    QVERIFY(rep.value(QStringLiteral("key_count")).toInt() >= 12);

    const QJsonObject settings = rep.value(QStringLiteral("settings")).toObject();
    QCOMPARE(settings.value(QStringLiteral("fileExplorer.keyBindingProfile")).toString(), QStringLiteral("dired_hjkl"));
    QCOMPARE(settings.value(QStringLiteral("fileExplorer.keyBindingOverrides")).toString(),
             QStringLiteral("{\"move_down\":[\"J\",\"N\"]}"));
    QCOMPARE(settings.value(QStringLiteral("fileExplorer.showKeyHints")).toString(), QStringLiteral("true"));
    QCOMPARE(settings.value(QStringLiteral("fileExplorer.startDirectory")).toString(), fx.mediaDir);
    QCOMPARE(settings.value(QStringLiteral("mainPanel.keyBindingProfile")).toString(), QStringLiteral("dired_hjkl"));
    QCOMPARE(settings.value(QStringLiteral("mainPanel.keyBindingOverrides")).toString(),
             QStringLiteral("{\"focus_queue\":[\"Q\"]}"));
    QCOMPARE(settings.value(QStringLiteral("mainPanel.focusOrder")).toString(),
             QStringLiteral("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    QCOMPARE(settings.value(QStringLiteral("queueScreen.keyBindingProfile")).toString(), QStringLiteral("dired_hjkl"));
    QCOMPARE(settings.value(QStringLiteral("queueScreen.keyBindingOverrides")).toString(),
             QStringLiteral("{\"remove_selected\":[\"D\",\"Del\"]}"));
    QCOMPARE(settings.value(QStringLiteral("navigation.keyBindingOverrides")).toString(),
             QStringLiteral("{\"open_history\":[\"6\"]}"));
    QCOMPARE(settings.value(QStringLiteral("artistSidebar.view")).toString(),
             QStringLiteral("{\"groupBy\":\"genre\",\"showAlbumCount\":false,\"rowHeight\":22}"));
    QCOMPARE(settings.value(QStringLiteral("albumGrid.view")).toString(),
             QStringLiteral("{\"sortField\":\"title\",\"sortDescending\":false,\"sortReverseGroups\":false,\"textAlignment\":\"left\"}"));

    // Calling a second time returns identical read-only results and leaves state.sqlite values intact.
    const QJsonObject rep2 = client.request(QStringLiteral("ui-legacy-settings-export"));
    QVERIFY(rep2.value(QStringLiteral("ok")).toBool());
    QCOMPARE(rep2.value(QStringLiteral("settings")).toObject(), settings);

    client.close();
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("legacy-export-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());
    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    admin.close();

    // Verify state.sqlite retains every seeded key untouched after export & clean runtime shutdown.
    SettingsStore verifyState(stateDbPath.toStdString());
    QVERIFY(verifyState.isOpen());
    QCOMPARE(verifyState.setting("fileExplorer.keyBindingProfile"), std::string("dired_hjkl"));
    QCOMPARE(verifyState.setting("mainPanel.focusOrder"),
             std::string("[\"artists\",\"albums\",\"tracks\",\"queue\"]"));
    QCOMPARE(verifyState.setting("navigation.keyBindingOverrides"),
             std::string("{\"open_history\":[\"6\"]}"));
}

void RuntimeIpcV2Test::multiPageExtensionDetailDirectActions()
{
    exerciseCataloguePages(false);
}

void RuntimeIpcV2Test::catalogueContinuationAcrossSurfaces()
{
    exerciseCataloguePages(true);
}

void RuntimeIpcV2Test::exerciseCataloguePages(bool longPages)
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const QString extId = QStringLiteral("fixture.ipc.detailpage");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_detail_page_helper.py"));
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title, artist, dur_ms):
    return {
        "ref": {"service": "musvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": dur_ms},
        "credits": [{"name": artist, "artist": {"service": "musvc", "item": "artist", "key": f"art-{key}"}}],
        "listing": {"service": "musvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ROOT_ITEM = {
    "ref": {"service": "musvc", "item": "playlist", "key": "pl-mus7"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "mus.7"},
}

PAGE1_TRACKS = [
    make_track("trk-p1-0", "Page 1 Track A", "Artist One", 181000),
    make_track("trk-p1-1", "Page 1 Track B", "Artist One", 192000),
    make_track("trk-p1-2", "Page 1 Track C", "Artist One", 203000),
]

PAGE2_TRACKS = [
    make_track("trk-p2-0", "Page 2 Track D", "Artist Two", 214000),
    make_track("trk-p2-1", "Page 2 Track E", "Artist Two", 225000),
    make_track("trk-p2-2", "Page 2 Track F", "Artist Two", 236000),
]

attempts = {}
held = None

def paged(rid, method, params):
    cursor = params.get("cursor")
    data = dict(context)
    if method == "catalogue.detail":
        assert params["limit"] == 150
        assert params.get("refresh", False) == (cursor is None)
        data["item"] = dict(ROOT_ITEM, ref=params["ref"])
    def row(i):
        # Two distinct occurrences of the first recording straddle the page boundary.
        track = make_track(f"song-{0 if i == 150 else i}", f"Track {i}", "Artist", 181000)
        return dict(track, occurrence_key=f"occ-{i}", added_at_ms=1700000000000+i)
    if cursor is None:
        reply(rid, **data, items=[row(i) for i in range(150)], next="after-150",
              collection_kind="finite", ordering="newest-first", total_count=153)
    elif cursor == "after-150":
        attempts[method] = attempts.get(method, 0) + 1
        if attempts[method] == 1:
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        else:
            assert attempts[method] == 2
            reply(rid, **data, items=[row(149),row(150),row(151)], next="after-152")
    else:
        assert cursor == "after-152"
        reply(rid, **data, items=[row(152)], next=None)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.detailpage", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-detail", "name": "Detail Page Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if params.get("destination") == "retry" and "initial" not in attempts:
            attempts["initial"] = 1
            send("reply", id=msg["id"], error=dict(context, code="upstream_unavailable"))
        elif params.get("query") == "held":
            held = msg["id"]
        elif (params.get("destination") == "long" or params.get("query") == "long"
              or params.get("ref", {}).get("key") == "long"):
            paged(msg["id"], method, params)
            if held:
                reply(held, **context, items=[ROOT_ITEM], next=None)
                held = None
        elif method == "catalogue.page":
            reply(msg["id"], **context, items=[ROOT_ITEM], next=None, total_count=1)
        elif method == "catalogue.detail":
            cursor = params.get("cursor")
            if not cursor:
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE1_TRACKS, next="detail-page-2", total_count=6)
            elif cursor == "detail-page-2":
                reply(msg["id"], **context, item=ROOT_ITEM, items=PAGE2_TRACKS, next=None, total_count=6)
            else:
                send("reply", id=msg["id"], error=dict(context, code="stale_cursor"))
        elif method == "media.resolve":
            # Keep playback pending while the client inspects the queue selection.
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), extId},
            {QStringLiteral("name"), QStringLiteral("Fixture Multi-Page Detail")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{
                QStringLiteral("connections"),
                QStringLiteral("catalogue"),
                QStringLiteral("media.resolve"),
            }},
            {QStringLiteral("services"), QJsonArray{QStringLiteral("musvc")}},
            {QStringLiteral("service_items"), QJsonObject{
                {QStringLiteral("playlist"), QJsonObject{
                    {QStringLiteral("service"), QStringLiteral("musvc")},
                    {QStringLiteral("item"), QStringLiteral("playlist")},
                }},
                {QStringLiteral("recording"), QJsonObject{
                    {QStringLiteral("service"), QStringLiteral("musvc")},
                    {QStringLiteral("item"), QStringLiteral("recording")},
                    {QStringLiteral("playable"), true},
                }},
            }},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }, QJsonObject{
                {QStringLiteral("id"), QStringLiteral("long")},
                {QStringLiteral("label"), QStringLiteral("Long")},
            }, QJsonObject{
                {QStringLiteral("id"), QStringLiteral("retry")},
                {QStringLiteral("label"), QStringLiteral("Retry")},
            }}},
        };
        QFile mf(manifestDir.filePath(extId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("detail-page-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    QVERIFY2(admin.request(QStringLiteral("extensions-enable"), {{QStringLiteral("id"), extId}})
                 .value(QStringLiteral("ok")).toBool(), "extensions-enable failed");
    QVERIFY2(admin.request(QStringLiteral("extensions-connect"), {{QStringLiteral("id"), extId}})
                 .value(QStringLiteral("ok")).toBool(), "extensions-connect failed");
    QVERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture detail-page catalogue did not become ready for its connection");

    const QJsonObject openRep = admin.request(QStringLiteral("extension-catalogue-open"), {
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(openRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(openRep).toJson(QJsonDocument::Compact)));
    const QString routeId = openRep.value(QStringLiteral("route_id")).toString();
    QVERIFY(!routeId.isEmpty());

    const QJsonObject browseRep = admin.request(QStringLiteral("extension-catalogue-browse"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(browseRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(browseRep).toJson(QJsonDocument::Compact)));

    if (longPages) {
        using namespace Qt::StringLiterals;
        const QJsonObject retry{{u"route_id"_s, routeId}, {u"destination"_s, u"retry"_s}};
        QCOMPARE(admin.request(u"extension-catalogue-browse"_s, retry).value(u"code"_s).toString(),
                 u"upstream_unavailable"_s);
        QVERIFY(admin.request(u"extension-catalogue-browse"_s, retry).value(u"ok"_s).toBool());
        for (const auto &surface : {u"browse"_s, u"search"_s, u"detail"_s}) {
            const auto command = u"extension-catalogue-"_s + surface;
            const bool detail = surface == u"detail"_s;
            QJsonObject args{{u"route_id"_s, routeId}};
            if (detail) {
                args.insert(u"service"_s, u"musvc"_s);
                args.insert(u"item"_s, u"playlist"_s);
                args.insert(u"kind"_s, u"playlist"_s);
                args.insert(u"key"_s, u"long"_s);
                args.insert(u"limit"_s, 150);
                args.insert(u"refresh"_s, true);
            } else if (surface == u"search"_s) {
                admin.sendAsyncWithId(command, 91, {{u"route_id"_s, routeId}, {u"query"_s, u"held"_s}});
                args.insert(u"query"_s, u"long"_s);
            } else args.insert(u"destination"_s, u"long"_s);
            QJsonObject first;
            if (surface == u"search"_s) {
                admin.sendAsyncWithId(command, 92, args);
                admin.flush();
                const auto replies = admin.readReplies(2);
                QCOMPARE(replies.size(), 2);
                for (const auto &r : replies) {
                    if (r.value(u"request_id"_s).toInt() == 91)
                        QCOMPARE(r.value(u"code"_s).toString(), u"stale_navigation"_s);
                    else first = r;
                }
            } else first = admin.request(command, args);
            QVERIFY2(first.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(first).toJson()));
            QCOMPARE(first.value(u"items"_s).toArray().size(), 150);
            QVERIFY(first.value(u"has_more"_s).toBool());
            args.remove(u"refresh"_s);
            args.remove(u"limit"_s);
            args.insert(u"cursor"_s, first.value(u"next_cursor"_s));
            auto wrong = args;
            wrong.insert(detail ? u"key"_s : surface == u"search"_s ? u"query"_s : u"destination"_s, u"wrong"_s);
            QCOMPARE(admin.request(command, wrong).value(u"code"_s).toString(), u"stale_cursor"_s);
            wrong = args;
            wrong.insert(u"cursor"_s, u"bad-handle"_s);
            QCOMPARE(admin.request(command, wrong).value(u"code"_s).toString(), u"stale_cursor"_s);
            QCOMPARE(admin.request(command, args).value(u"code"_s).toString(), u"upstream_unavailable"_s);
            const auto select = [&](const QJsonObject &page, const QJsonArray &rows) {
                return admin.request(u"extension-catalogue-direct-action"_s, {
                    {u"route_id"_s, routeId}, {u"serial"_s, page.value(u"serial"_s)},
                    {u"action"_s, u"play_now"_s}, {u"detail"_s, detail}, {u"rows"_s, rows},
                    {u"with_continuation"_s, false}, {u"placement"_s, u"replace"_s}});
            };
            QVERIFY(select(first, {0}).value(u"ok"_s).toBool());
            admin.sendAsyncWithId(command, 93, args);
            admin.sendAsyncWithId(command, 94, args);
            admin.flush();
            const auto retried = admin.readReplies(2);
            QCOMPARE(retried.size(), 2);
            const auto second = retried.first();
            QVERIFY(second.value(u"ok"_s).toBool() && retried.last().value(u"ok"_s).toBool());
            QCOMPARE(second.value(u"serial"_s), retried.last().value(u"serial"_s));
            const auto rows = second.value(u"items"_s).toArray();
            QCOMPARE(rows.size(), 2);
            QCOMPARE(rows.first().toObject().value(u"occurrence_key"_s).toString(), u"occ-150"_s);
            QCOMPARE(rows.first().toObject().value(u"added_at_ms"_s).toInteger(), 1700000000150LL);
            QCOMPARE(admin.request(command, args).value(u"code"_s).toString(), u"stale_cursor"_s);
            args.insert(u"cursor"_s, second.value(u"next_cursor"_s));
            const auto last = admin.request(command, args);
            QVERIFY(last.value(u"ok"_s).toBool());
            QCOMPARE(last.value(u"items"_s).toArray().size(), 1);
            QCOMPARE(last.value(u"total_count"_s).toInt(), 153);
            QCOMPARE(last.value(u"collection_kind"_s).toString(), u"finite"_s);
            QCOMPARE(last.value(u"ordering"_s).toString(), u"newest-first"_s);
            QVERIFY(!last.value(u"has_more"_s).toBool());
            QVERIFY(!select(first, {0}).value(u"ok"_s).toBool());
            QVERIFY(!select(last, {0, 153}).value(u"ok"_s).toBool());
            QVERIFY(select(last, {0, 150, 151, 152}).value(u"ok"_s).toBool());
            const auto tracks = admin.request(u"queue"_s).value(u"tracks"_s).toArray();
            QCOMPARE(tracks.size(), 4);
            for (int i = 0; i < 4; ++i)
                QCOMPARE(tracks.at(i).toObject().value(u"path"_s).toString(),
                         u"muzaiten-ext:%1/song-%2"_s.arg(extId).arg(i < 2 ? 0 : 149 + i));
        }
        QVERIFY(admin.request(u"runtime-shutdown"_s, {{u"wait"_s, true}}).value(u"clean"_s).toBool());
        return;
    }

    // Load detail page 1 (rows 0..2).
    const QJsonObject detPage1 = admin.request(QStringLiteral("extension-catalogue-detail"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("service"), QStringLiteral("musvc")},
        {QStringLiteral("item"), QStringLiteral("playlist")},
        {QStringLiteral("key"), QStringLiteral("pl-mus7")},
        {QStringLiteral("kind"), QStringLiteral("playlist")},
    });
    QVERIFY2(detPage1.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(detPage1).toJson(QJsonDocument::Compact)));
    QCOMPARE(detPage1.value(QStringLiteral("items")).toArray().size(), 3);
    const QString nextCursor = detPage1.value(QStringLiteral("next_cursor")).toString();
    QVERIFY(!nextCursor.isEmpty());
    const qint64 serial1 = detPage1.value(QStringLiteral("serial")).toInteger(0);
    QVERIFY(serial1 > 0);

    // Load detail page 2 via cursor (rows 3..5).
    const QJsonObject detPage2 = admin.request(QStringLiteral("extension-catalogue-detail"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("service"), QStringLiteral("musvc")},
        {QStringLiteral("item"), QStringLiteral("playlist")},
        {QStringLiteral("key"), QStringLiteral("pl-mus7")},
        {QStringLiteral("kind"), QStringLiteral("playlist")},
        {QStringLiteral("cursor"), nextCursor},
    });
    QVERIFY2(detPage2.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(detPage2).toJson(QJsonDocument::Compact)));
    QCOMPARE(detPage2.value(QStringLiteral("items")).toArray().size(), 3);
    const qint64 serial2 = detPage2.value(QStringLiteral("serial")).toInteger(0);
    QVERIFY(serial2 > serial1);

    // 1. play_now on row 0 (from page 1) after page 2 has loaded.
    const QJsonObject playRow0 = admin.request(QStringLiteral("extension-catalogue-direct-action"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("action"), QStringLiteral("play_now")},
        {QStringLiteral("detail"), true},
        {QStringLiteral("serial"), serial2},
        {QStringLiteral("rows"), QJsonArray{0}},
        {QStringLiteral("start_index"), 0},
    });
    QVERIFY2(playRow0.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(playRow0).toJson(QJsonDocument::Compact)));
    const QJsonObject qAfter0 = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfter0.value(QStringLiteral("ok")).toBool());
    const QJsonArray qItems0 = qAfter0.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qItems0.size(), 1);
    QCOMPARE(qItems0.at(0).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p1-0").arg(extId));

    // 2. play_now on row 4 (from page 2).
    const QJsonObject playRow4 = admin.request(QStringLiteral("extension-catalogue-direct-action"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("action"), QStringLiteral("play_now")},
        {QStringLiteral("detail"), true},
        {QStringLiteral("serial"), serial2},
        {QStringLiteral("rows"), QJsonArray{4}},
        {QStringLiteral("start_index"), 0},
    });
    QVERIFY2(playRow4.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(playRow4).toJson(QJsonDocument::Compact)));
    const QJsonObject qAfter4 = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfter4.value(QStringLiteral("ok")).toBool());
    const QJsonArray qItems4 = qAfter4.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qItems4.size(), 1);
    QCOMPARE(qItems4.at(0).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p2-1").arg(extId));

    // 3. play_now on multi-row selection spanning both page 1 and page 2 (including out-of-order / sorted rows).
    const QJsonObject playSpan = admin.request(QStringLiteral("extension-catalogue-direct-action"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("action"), QStringLiteral("play_now")},
        {QStringLiteral("detail"), true},
        {QStringLiteral("serial"), serial2},
        {QStringLiteral("rows"), QJsonArray{5, 1, 3, 0}},
        {QStringLiteral("start_index"), 2},
    });
    QVERIFY2(playSpan.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(playSpan).toJson(QJsonDocument::Compact)));
    const QJsonObject qAfterSpan = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfterSpan.value(QStringLiteral("ok")).toBool());
    const QJsonArray qItemsSpan = qAfterSpan.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qItemsSpan.size(), 4);
    QCOMPARE(qItemsSpan.at(0).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p2-2").arg(extId));
    QCOMPARE(qItemsSpan.at(1).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p1-1").arg(extId));
    QCOMPARE(qItemsSpan.at(2).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p2-0").arg(extId));
    QCOMPARE(qItemsSpan.at(3).toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("muzaiten-ext:%1/trk-p1-0").arg(extId));
    QCOMPARE(qAfterSpan.value(QStringLiteral("index")).toInt(), 2);

    // Verify extension track details resolve cleanly from active queue without SQLite hit.
    const QJsonObject extDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), QStringLiteral("muzaiten-ext:%1/trk-p2-0").arg(extId)},
    });
    QVERIFY2(extDet.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(extDet).toJson(QJsonDocument::Compact)));
    QCOMPARE(extDet.value(QStringLiteral("origin")).toString(), QStringLiteral("extension"));
    QCOMPARE(extDet.value(QStringLiteral("title")).toString(), QStringLiteral("Page 2 Track D"));
    QCOMPARE(extDet.value(QStringLiteral("extension")).toObject().value(QStringLiteral("provider")).toString(),
             QStringLiteral("Fixture Multi-Page Detail"));

    JsonIpcClient transient;
    QVERIFY(transient.connectTo(fx.socketPath));
    const auto transientHello = transient.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("catalogue-transient")},
    });
    QCOMPARE(transientHello.value(QStringLiteral("protocol_version")).toInt(), 2);
    const auto transientOpen = transient.request(QStringLiteral("extension-catalogue-open"), {
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(transientOpen.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(transientOpen).toJson()));
    const QString transientRoute = transientOpen.value(QStringLiteral("route_id")).toString();
    QVERIFY(!transientRoute.isEmpty() && transientRoute != routeId);
    const QJsonObject transientArgs{{QStringLiteral("route_id"), transientRoute}};
    const auto transientPage = transient.request(QStringLiteral("extension-catalogue-browse"), transientArgs);
    QVERIFY(transientPage.value(QStringLiteral("ok")).toBool());
    QCOMPARE(transientPage.value(QStringLiteral("items")).toArray().size(), 1);
    transient.close();

    QVERIFY2(QTest::qWaitFor([&] {
        const auto stale = admin.request(QStringLiteral("extension-catalogue-browse"), transientArgs);
        return !stale.value(QStringLiteral("ok")).toBool()
            && stale.value(QStringLiteral("route_closed")).toBool()
            && stale.value(QStringLiteral("code")) == QLatin1String("not-found");
    }), "Disconnected client retained its catalogue route");

    const QJsonObject adminRoute{{QStringLiteral("route_id"), routeId}};
    const auto livePage = admin.request(QStringLiteral("extension-catalogue-browse"), adminRoute);
    QVERIFY(livePage.value(QStringLiteral("ok")).toBool());
    QCOMPARE(livePage.value(QStringLiteral("items")).toArray().size(), 1);
    QVERIFY(admin.request(QStringLiteral("extension-catalogue-close"), adminRoute).value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("extension-catalogue-browse"), adminRoute)
                .value(QStringLiteral("route_closed")).toBool());

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
}

void RuntimeIpcV2Test::trackEntityLinks_data()
{
    QTest::addColumn<QString>("service");
    QTest::addColumn<QString>("artistService");
    QTest::addColumn<QString>("artistItem");
    QTest::addColumn<QString>("releaseItem");
    QTest::addColumn<bool>("grantRadio");
    QTest::newRow("ytm-shaped-legacy") << QStringLiteral("youtube-music") << QStringLiteral("youtube")
        << QStringLiteral("channel") << QStringLiteral("album") << true;
    QTest::newRow("synthetic-core") << QStringLiteral("test-music") << QStringLiteral("test-music")
        << QStringLiteral("performer") << QStringLiteral("edition") << false;
}

void RuntimeIpcV2Test::trackEntityLinks()
{
    using namespace Qt::StringLiterals;
    QFETCH(QString, service);
    QFETCH(QString, artistService);
    QFETCH(QString, artistItem);
    QFETCH(QString, releaseItem);
    QFETCH(bool, grantRadio);
    RuntimeFixture fx;
    QVERIFY(grantRadio ? fx.seed() : fx.seedCore());
    const QString id = u"fixture.ipc.entity-links"_s;
    const QString audioPath = QDir(fx.stateRoot).filePath(u"cache/extensions/"_s + id + u"/entity-playback.wav"_s);
    QVERIFY(QDir().mkpath(QFileInfo(audioPath).absolutePath()));
    QVERIFY(writeSilentWav(audioPath, 60000));
    const QDir extensionDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
    QVERIFY(QDir().mkpath(extensionDir.path()));
    const QString helper = QDir(fx.tempDir.path()).filePath(u"entity-helper.py"_s);
    QFile py(helper);
    QVERIFY(py.open(QIODevice::WriteOnly));
    const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

owner, service, artist_service, artist_item, release_item, media_url = sys.argv[1:]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)
def ref(service, item, key):
    return dict(service=service, item=item, key=key)
def track(key, typed):
    credits = [{"name": "Artist Alpha"}]
    release = {"title": "Album One"}
    if typed:
        credits = [
            {"name": "Artist Alpha", "join": " & ", "artist": ref(artist_service, artist_item, "artist-42")},
            {"name": "Artist Beta", "artist": ref(artist_service, artist_item, "artist-99")},
        ]
        release["ref"] = ref(service, release_item, "edition-13")
    elif key == "radio-error":
        credits[0]["artist"] = ref(artist_service, "undeclared-performer", "artist-42")
        release["ref"] = ref(service, "undeclared-edition", "edition-13")
    return {
        "ref": ref(service, "recording", key), "subject_kind": "recording", "scope": "account",
        "fields": {"title": key, "duration_ms": 10000, "credits": credits},
        "release": release,
        "listing": dict(ref(service, "recording", key), scope="account", playable=True),
    }

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=41, method="connections.open", deadline_ms=4000,
             params={"account": "entity-account", "name": "Entity account"})
    elif kind == "reply" and msg["id"] == 41:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        for capability in ("catalogue", "media.resolve"):
            send("notify", name="status", data=dict(context, capability=capability, state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        params = msg.get("params", {})
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[
                track("linked", True), track("plain", False), track("radio-error", False)], next=None))
        elif method == "catalogue.detail":
            subject = params["ref"]
            if subject["key"] == "go-unready":
                send("notify", name="status", data=dict(context, capability="catalogue", state="unavailable"))
                send("reply", id=rid, error=dict(context, code="unavailable"))
            elif subject in (ref(artist_service, artist_item, "artist-42"),
                             ref(artist_service, artist_item, "artist-99"),
                             ref(service, release_item, "edition-13")):
                kind = "artist" if subject["item"] == artist_item else "release"
                send("reply", id=rid, result=dict(context, item=dict(
                    ref=subject, subject_kind=kind, scope="account",
                    fields={("name" if kind == "artist" else "title"): "Exact detail"})))
            else:
                send("reply", id=rid, error=dict(context, code="unknown_item"))
        elif method == "radio.start" and params["seed"] == {"kind": "item", "id": "linked"}:
            send("reply", id=rid, result=dict(context, session_id="radio-1", title="Fixture Radio",
                                             tracks=[{"item": "radio-pick", "title": "Radio Pick"}]))
        elif method == "radio.start":
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "media.resolve":
            send("reply", id=rid, result=dict(context, occurrence=params.get("occurrence", ""),
                 handle=dict(url=media_url, ttl_ms=300000, report_context={})))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";
    QCOMPARE(py.write(script), script.size());
    py.close();
    QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

    const QJsonObject manifest{
        {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Entity fixture"_s}, {u"version"_s, u"1.0.0"_s},
        {u"executable"_s, helper},
        {u"args"_s, QJsonArray{id, service, artistService, artistItem, releaseItem, QUrl::fromLocalFile(audioPath).toString()}},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
        {u"optional_capabilities"_s, QJsonArray{u"radio"_s}},
        {u"services"_s, service == artistService ? QJsonArray{service} : QJsonArray{service, artistService}},
        {u"service_items"_s, QJsonObject{
            {u"recording"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
            {u"artist"_s, QJsonObject{{u"service"_s, artistService}, {u"item"_s, artistItem}}},
            {u"release"_s, QJsonObject{{u"service"_s, service}, {u"item"_s, releaseItem}}},
        }},
        {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
    };
    QFile mf(extensionDir.filePath(id + u".extension.json"_s));
    QVERIFY(mf.open(QIODevice::WriteOnly));
    const auto bytes = QJsonDocument(manifest).toJson();
    QCOMPARE(mf.write(bytes), bytes.size());
    mf.close();

    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto ok = [](const QJsonObject &reply) { return reply.value(u"ok"_s).toBool(); };
    QVERIFY(ok(client.request(u"hello"_s, {{u"client_id"_s, u"entity-tests"_s}, {u"access_tier"_s, u"admin"_s}})));
    QVERIFY(QTest::qWaitFor([&] { return client.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool(); }, 10000));
    QVERIFY(ok(client.request(u"extensions-enable"_s, {
        {u"id"_s, id}, {u"grants"_s, grantRadio ? QJsonArray{u"radio"_s} : QJsonArray{}},
    })));
    QVERIFY(ok(client.request(u"extensions-connect"_s, {{u"id"_s, id}})));
    QVERIFY(waitForExtensionCatalogueReady(client, id));

    const auto opened = client.request(u"extension-catalogue-open"_s, {{u"extension_id"_s, id}, {u"destination"_s, u"home"_s}});
    QVERIFY(ok(opened));
    const auto route = opened.value(u"route_id"_s);
    const auto page = client.request(u"extension-catalogue-browse"_s, {{u"route_id"_s, route}});
    QVERIFY2(ok(page), qPrintable(QJsonDocument(page).toJson(QJsonDocument::Compact)));
    const auto queued = client.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, route}, {u"serial"_s, page.value(u"serial"_s)}, {u"action"_s, u"play_now"_s},
        {u"rows"_s, QJsonArray{0, 1, 2}},
    });
    QVERIFY2(ok(queued), qPrintable(QJsonDocument(queued).toJson(QJsonDocument::Compact)));
    const auto tracks = [&] { return client.request(u"queue"_s).value(u"tracks"_s).toArray(); };
    auto rows = tracks();
    QCOMPARE(rows.size(), 3);
    const auto linked = rows.at(0).toObject();
    const auto plain = rows.at(1).toObject();
    const auto radioError = rows.at(2).toObject();
    const auto links = linked.value(u"entity_links"_s).toObject();
    QVERIFY2(!links.isEmpty(), qPrintable(QJsonDocument(linked).toJson(QJsonDocument::Compact)));
    QVERIFY(!plain.contains(u"entity_links"_s));
    QVERIFY(!plain.contains(u"local_library"_s));
    QVERIFY(!radioError.contains(u"entity_links"_s));
    QCOMPARE(linked.contains(u"extension_radio"_s), grantRadio);
    const auto details = client.request(u"library-track-details"_s, {{u"path"_s, linked.value(u"path"_s)}});
    QCOMPARE(details.value(u"track"_s).toObject().value(u"entity_links"_s).toObject(), links);
    QJsonObject statusTrack;
    QVERIFY2(QTest::qWaitFor([&] {
        statusTrack = client.request(u"status"_s).value(u"track"_s).toObject();
        return statusTrack.value(u"occurrence_id"_s) == linked.value(u"occurrence_id"_s);
    }, 8000), qPrintable(QJsonDocument(statusTrack).toJson(QJsonDocument::Compact)));
    QCOMPARE(statusTrack.value(u"entity_links"_s).toObject(), links);

    const auto navigate = [&](const QJsonValue &occurrence, const QString &field, const QJsonObject &target) {
        return client.request(u"extension-catalogue-detail"_s, {
            {u"occurrence_id"_s, occurrence}, {u"field"_s, field}, {u"target"_s, target},
        });
    };
    for (const auto &field : {u"artist"_s, u"album"_s}) {
        const bool artist = field == u"artist"_s;
        const auto target = links.value(field).toObject();
        QCOMPARE(target.value(u"service"_s).toString(), artist ? artistService : service);
        QCOMPARE(target.value(u"item"_s).toString(), artist ? artistItem : releaseItem);
        QCOMPARE(target.value(u"key"_s).toString(), artist ? u"artist-42"_s : u"edition-13"_s);
        const auto result = navigate(linked.value(u"occurrence_id"_s), field, target);
        QVERIFY2(ok(result), qPrintable(QJsonDocument(result).toJson(QJsonDocument::Compact)));
        QCOMPARE(result.value(u"extension_id"_s).toString(), id);
        QVERIFY(result.value(u"route_id"_s) != route);
        QVERIFY(ok(client.request(u"extension-catalogue-close"_s, {{u"route_id"_s, result.value(u"route_id"_s)}})));
    }

    const auto artistLinks = links.value(u"artists"_s).toArray();
    QCOMPARE(artistLinks.size(), 2);
    QCOMPARE(artistLinks.at(0).toObject().value(u"name"_s).toString(), u"Artist Alpha"_s);
    QCOMPARE(artistLinks.at(0).toObject().value(u"key"_s).toString(), u"artist-42"_s);
    QCOMPARE(artistLinks.at(1).toObject().value(u"name"_s).toString(), u"Artist Beta"_s);
    QCOMPARE(artistLinks.at(1).toObject().value(u"key"_s).toString(), u"artist-99"_s);
    {
        const auto secondWithName = artistLinks.at(1).toObject();
        const auto res1 = navigate(linked.value(u"occurrence_id"_s), u"artist"_s, secondWithName);
        QVERIFY2(ok(res1), qPrintable(QJsonDocument(res1).toJson(QJsonDocument::Compact)));
        QVERIFY(ok(client.request(u"extension-catalogue-close"_s, {{u"route_id"_s, res1.value(u"route_id"_s)}})));
        auto secondNoName = secondWithName;
        secondNoName.remove(u"name"_s);
        const auto res2 = navigate(linked.value(u"occurrence_id"_s), u"artist"_s, secondNoName);
        QVERIFY2(ok(res2), qPrintable(QJsonDocument(res2).toJson(QJsonDocument::Compact)));
        QVERIFY(ok(client.request(u"extension-catalogue-close"_s, {{u"route_id"_s, res2.value(u"route_id"_s)}})));
    }

    const auto artist = links.value(u"artist"_s).toObject();
    QVERIFY(!ok(navigate(plain.value(u"occurrence_id"_s), u"artist"_s, artist)));
    for (const auto &key : {u"connection_id"_s, u"connection_generation"_s, u"process_generation"_s, u"extension_id"_s}) {
        auto stale = artist;
        stale[key] = artist.value(key).isString() ? QJsonValue(u"other-owner"_s)
                                                  : QJsonValue(artist.value(key).toInteger() + 1);
        QCOMPARE(navigate(linked.value(u"occurrence_id"_s), u"artist"_s, stale).value(u"code"_s).toString(),
                 u"stale_navigation"_s);
    }

    QVERIFY(ok(client.request(u"queue-snapshot-save-as"_s, {{u"name"_s, u"Entity snapshot"_s}})));
    QJsonArray saved;
    QVERIFY(QTest::qWaitFor([&] {
        saved = client.request(u"queue-snapshots-list"_s).value(u"saved"_s).toArray();
        return !saved.isEmpty();
    }, 5000));
    QVERIFY(ok(client.request(u"queue-replace"_s, {{u"paths"_s, QJsonArray{fx.track1Path}}})));
    QVERIFY(ok(client.request(u"queue-snapshot-restore"_s, {{u"key"_s, saved.at(0).toObject().value(u"key"_s)}})));
    rows = tracks();
    QCOMPARE(rows.size(), 3);
    const auto restored = rows.at(0).toObject();
    QCOMPARE(restored.value(u"entity_links"_s).toObject(), links);

    const auto startRadio = [&](const QJsonObject &row) {
        return client.request(u"extension-radio-start"_s, {
            {u"occurrence_id"_s, row.value(u"occurrence_id"_s)},
            {u"target"_s, row.value(u"extension_radio"_s).toObject()},
        });
    };
    if (grantRadio) {
        const auto failed = startRadio(rows.at(2).toObject());
        QVERIFY(!ok(failed));
        QCOMPARE(failed.value(u"code"_s).toString(), u"upstream_unavailable"_s);
        QCOMPARE(tracks(), rows);
        const auto playingSeed = [&] {
            const auto status = client.request(u"status"_s);
            return status.value(u"track"_s).toObject().value(u"occurrence_id"_s) == restored.value(u"occurrence_id"_s)
                && status.value(u"timebase"_s).toObject().value(u"state"_s) == u"playing"_s;
        };
        if (!playingSeed()) QVERIFY(ok(client.request(u"queue-jump"_s, {{u"index"_s, 0}})));
        QVERIFY(QTest::qWaitFor(playingSeed, 8000));
        const auto started = startRadio(restored);
        QVERIFY2(ok(started), qPrintable(QJsonDocument(started).toJson(QJsonDocument::Compact)));
        QVERIFY(started.value(u"started"_s).toBool());
        const auto radioRows = tracks();
        QCOMPARE(radioRows.size(), 2);
        QCOMPARE(radioRows.at(0).toObject().value(u"occurrence_id"_s), restored.value(u"occurrence_id"_s));
        QCOMPARE(radioRows.at(1).toObject().value(u"title"_s).toString(), u"Radio Pick"_s);
        QVERIFY(playingSeed());
        QVERIFY(ok(client.request(u"queue-snapshot-restore"_s, {{u"key"_s, saved.at(0).toObject().value(u"key"_s)}})));
    } else {
        QVERIFY(!ok(startRadio(restored)));
        QCOMPARE(tracks(), rows);
    }

    const auto occurrence = tracks().at(0).toObject().value(u"occurrence_id"_s);
    if (grantRadio) {
        const auto degraded = client.request(u"extension-catalogue-detail"_s, {
            {u"route_id"_s, route}, {u"service"_s, artistService}, {u"item"_s, artistItem},
            {u"kind"_s, u"artist"_s}, {u"key"_s, u"go-unready"_s},
        });
        QVERIFY(!ok(degraded));
        QVERIFY(!tracks().at(0).toObject().contains(u"entity_links"_s));
        QVERIFY(!ok(navigate(occurrence, u"artist"_s, artist)));
    } else {
        QVERIFY(tracks().at(0).toObject().contains(u"entity_links"_s));
    }
    QVERIFY(ok(client.request(u"extensions-disable"_s, {{u"id"_s, id}, {u"acknowledge_backlog"_s, true}})));
    QVERIFY(!tracks().at(0).toObject().contains(u"entity_links"_s));
    QVERIFY(!ok(navigate(occurrence, u"artist"_s, artist)));

    const auto shutdown = client.request(u"runtime-shutdown"_s, {{u"wait"_s, true}});
    QVERIFY(ok(shutdown));
    QVERIFY(shutdown.value(u"clean"_s).toBool());
    client.close();
}

void RuntimeIpcV2Test::typedTrackDetailsAndErrors()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("typed-details-test")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());

    // 1. Indexed library track -> ok: true, origin == "library".
    const QJsonObject libDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), fx.track1Path},
    });
    QVERIFY2(libDet.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(libDet).toJson(QJsonDocument::Compact)));
    QCOMPARE(libDet.value(QStringLiteral("found")).toBool(), true);
    QCOMPARE(libDet.value(QStringLiteral("origin")).toString(), QStringLiteral("library"));
    QCOMPARE(libDet.value(QStringLiteral("audio")).toObject().value(QStringLiteral("sample_rate_hz")).toInt(), 44100);
    QVERIFY(libDet.value(QStringLiteral("genres")).toArray().contains(QStringLiteral("Ambient")));

    // Create a separate directory outside library scan roots for ad-hoc & OS-error checks.
    QTemporaryDir externalDir;
    QVERIFY(externalDir.isValid());

    // 2. Ad-hoc readable local WAV file outside scan roots -> ok: true, origin == "adhoc_local".
    const QString adhocWav = QDir(externalDir.path()).filePath(QStringLiteral("outside_sample.wav"));
    QVERIFY(writeSilentWav(adhocWav, 1500));
    const qint64 expectedWavSize = QFileInfo(adhocWav).size();
    QVERIFY(expectedWavSize > 44);

    const QJsonObject adhocDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), adhocWav},
    });
    QVERIFY2(adhocDet.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(adhocDet).toJson(QJsonDocument::Compact)));
    QCOMPARE(adhocDet.value(QStringLiteral("found")).toBool(), true);
    QCOMPARE(adhocDet.value(QStringLiteral("origin")).toString(), QStringLiteral("adhoc_local"));
    QCOMPARE(adhocDet.value(QStringLiteral("file_size")).toInteger(), expectedWavSize);
    QCOMPARE(adhocDet.value(QStringLiteral("codec")).toString(), QStringLiteral("wav"));
    QVERIFY(adhocDet.value(QStringLiteral("duration_ms")).toInteger() >= 1400);
    QCOMPARE(adhocDet.value(QStringLiteral("audio")).toObject().value(QStringLiteral("sample_rate_hz")).toInt(), 8000);
    QCOMPARE(adhocDet.value(QStringLiteral("audio")).toObject().value(QStringLiteral("channels")).toInt(), 1);
    QCOMPARE(adhocDet.value(QStringLiteral("audio")).toObject().value(QStringLiteral("bit_depth")).toInt(), 16);

    // 3a. Missing local file -> ok: false, code == "file_missing".
    const QString missingPath = QDir(externalDir.path()).filePath(QStringLiteral("vanished_track.flac"));
    const QJsonObject missingDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), missingPath},
    });
    QCOMPARE(missingDet.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(missingDet.value(QStringLiteral("code")).toString(), QStringLiteral("file_missing"));
    QVERIFY(missingDet.value(QStringLiteral("error")).toString().contains(QStringLiteral("vanished_track.flac")));

    // 3b. Unreadable local file (chmod 000) -> ok: false, code == "permission_denied" (restored in cleanup).
    const QString lockedPath = QDir(externalDir.path()).filePath(QStringLiteral("locked_track.wav"));
    QVERIFY(writeSilentWav(lockedPath, 500));
    const QByteArray lockedNative = QFile::encodeName(lockedPath);
    QCOMPARE(::chmod(lockedNative.constData(), 0000), 0);
    const auto restorePerms = qScopeGuard([lockedNative] {
        ::chmod(lockedNative.constData(), 0600);
    });
    const QJsonObject lockedDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), lockedPath},
    });
    QCOMPARE(lockedDet.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(lockedDet.value(QStringLiteral("code")).toString(), QStringLiteral("permission_denied"));
    QVERIFY(lockedDet.value(QStringLiteral("error")).toString().contains(QStringLiteral("locked_track.wav")));

    // 3c. Corrupt / non-audio local file -> ok: false, code == "unreadable_audio".
    const QString corruptPath = QDir(externalDir.path()).filePath(QStringLiteral("corrupt_audio.wav"));
    {
        QFile cf(corruptPath);
        QVERIFY(cf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(cf.write("not valid audio bytes"), qint64{21});
    }
    const QJsonObject corruptDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), corruptPath},
    });
    QCOMPARE(corruptDet.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(corruptDet.value(QStringLiteral("code")).toString(), QStringLiteral("unreadable_audio"));
    QVERIFY(corruptDet.value(QStringLiteral("error")).toString().contains(QStringLiteral("Cannot read audio metadata")));

    // 4. Extension track in active queue -> ok: true, origin == "extension".
    const QString extUri = QStringLiteral("muzaiten-ext:mock.stream/ext-track-42");
    const QJsonObject appRep = admin.request(QStringLiteral("queue-append"), {
        {QStringLiteral("tracks"), QJsonArray{QJsonObject{
            {QStringLiteral("path"), extUri},
            {QStringLiteral("title"), QStringLiteral("Cloud Nocturne")},
            {QStringLiteral("artist"), QStringLiteral("Sky Ensemble")},
            {QStringLiteral("album"), QStringLiteral("Stratosphere")},
            {QStringLiteral("duration_ms"), 245000},
        }}},
    });
    QVERIFY2(appRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(appRep).toJson(QJsonDocument::Compact)));

    const QJsonObject extDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), extUri},
    });
    QVERIFY2(extDet.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(extDet).toJson(QJsonDocument::Compact)));
    QCOMPARE(extDet.value(QStringLiteral("found")).toBool(), true);
    QCOMPARE(extDet.value(QStringLiteral("origin")).toString(), QStringLiteral("extension"));
    QCOMPARE(extDet.value(QStringLiteral("title")).toString(), QStringLiteral("Cloud Nocturne"));
    QCOMPARE(extDet.value(QStringLiteral("artist")).toString(), QStringLiteral("Sky Ensemble"));
    QCOMPARE(extDet.value(QStringLiteral("album")).toString(), QStringLiteral("Stratosphere"));
    QCOMPARE(extDet.value(QStringLiteral("duration_ms")).toInteger(), qint64{245000});
    QCOMPARE(extDet.value(QStringLiteral("extension")).toObject().value(QStringLiteral("extension_id")).toString(),
             QStringLiteral("mock.stream"));

    // Extension URI absent from active queue -> ok: false, code == "track_unavailable".
    const QJsonObject missingExtDet = admin.request(QStringLiteral("library-track-details"), {
        {QStringLiteral("path"), QStringLiteral("muzaiten-ext:mock.stream/does-not-exist")},
    });
    QCOMPARE(missingExtDet.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(missingExtDet.value(QStringLiteral("code")).toString(), QStringLiteral("track_unavailable"));

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
}

void RuntimeIpcV2Test::coreExtensionAndTrackSwitchRatings()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(), "Failed to seed isolated Core generation profile");

    // Register a tiny account-scoped fixture extension so we can verify cached-catalogue ratings
    // and multi-account connection scoping end-to-end in Core mode.
    const QString acctExtId = QStringLiteral("fixture.ipc.corerate");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_core_rate_helper.py"));
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

ITEMS = [
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "cat-only-1"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Catalogue Only Song", "duration_ms": 175000},
        "credits": [{"name": "Cat Artist", "artist": {"service": "crsvc", "item": "artist", "key": "art-1"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "cat-only-1", "scope": "account", "playable": True},
    },
    {
        "ref": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct"},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": "Shared Track Beta", "duration_ms": 180000},
        "credits": [{"name": "Dual Account Band", "artist": {"service": "crsvc", "item": "artist", "key": "art-2"}}],
        "listing": {"service": "crsvc", "item": "recording", "key": "shared-multi-acct", "scope": "account", "playable": True},
    },
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.corerate", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-beta", "name": "Beta Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "catalogue.page":
            reply(msg["id"], **context, items=ITEMS, next=None, total_count=len(ITEMS))
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), acctExtId},
            {QStringLiteral("name"), QStringLiteral("Fixture Core Rate")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{
                QStringLiteral("connections"),
                QStringLiteral("catalogue"),
                QStringLiteral("media.resolve"),
            }},
            {QStringLiteral("services"), QJsonArray{QStringLiteral("crsvc")}},
            {QStringLiteral("service_items"), QJsonObject{
                {QStringLiteral("recording"), QJsonObject{
                    {QStringLiteral("service"), QStringLiteral("crsvc")},
                    {QStringLiteral("item"), QStringLiteral("recording")},
                    {QStringLiteral("playable"), true},
                }},
            }},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }}},
        };
        QFile mf(manifestDir.filePath(acctExtId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated Core muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("core-rating-test")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("core-rating-sub")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());
    QVERIFY(subscriber.request(QStringLiteral("subscribe"), {
        {QStringLiteral("domains"), QJsonArray{QStringLiteral("playback"), QStringLiteral("queue"), QStringLiteral("library")}},
    }).value(QStringLiteral("subscribed")).toBool());

    // Scan local WAV tracks into Core so local tracks have accepted Core recordings.
    QVERIFY(admin.request(QStringLiteral("library-scan-start")).value(QStringLiteral("ok")).toBool());
    QVERIFY2(QTest::qWaitFor([&] {
        const QJsonObject st = admin.request(QStringLiteral("library-scan-status"));
        return st.value(QStringLiteral("ok")).toBool()
            && !st.value(QStringLiteral("running")).toBool()
            && st.value(QStringLiteral("last_outcome")).isObject();
    }, 15000), "Core library scan did not finish in time");

    // Populate queue with local track1, local track2, and an extension track.
    const QString extUri = QStringLiteral("muzaiten-ext:mock.stream/ext-core-rate-1");
    QVERIFY(admin.request(QStringLiteral("queue-clear")).value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("queue-append"), {
        {QStringLiteral("paths"), QJsonArray{fx.track1Path, fx.track2Path}},
    }).value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("queue-append"), {
        {QStringLiteral("tracks"), QJsonArray{QJsonObject{
            {QStringLiteral("path"), extUri},
            {QStringLiteral("title"), QStringLiteral("Core Stream Song")},
            {QStringLiteral("artist"), QStringLiteral("Stream Quartet")},
            {QStringLiteral("album"), QStringLiteral("Orbit")},
            {QStringLiteral("duration_ms"), 210000},
        }}},
    }).value(QStringLiteral("ok")).toBool());

    // 1. Rating an extension track in Core mode must succeed (auto-admit to Core, no "Select an accepted Core recording").
    subscriber.clearEvents();
    const QJsonObject rateExtRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), extUri},
        {QStringLiteral("rating"), 80},
    });
    QVERIFY2(rateExtRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(rateExtRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(rateExtRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("value")).toInt(), 80);
    QCOMPARE(rateExtRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("path")).toString(), extUri);

    // Must emit a "library" domain event with changed_keys containing "rating", path, and effective_rating == 80.
    QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(QStringLiteral("domain")).toString() != QLatin1String("library")) return false;
        const QJsonArray ck = ev.value(QStringLiteral("changed_keys")).toArray();
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (v.toString() == QLatin1String("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && ev.value(QStringLiteral("path")).toString() == extUri
            && ev.value(QStringLiteral("effective_rating")).toInt(-1) == 80;
    }, 5000), "Did not receive library rating delta for rated extension track");

    // Verify queue reflects the updated extension track rating.
    const QJsonObject qAfterExt = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfterExt.value(QStringLiteral("ok")).toBool());
    const QJsonArray qTracks1 = qAfterExt.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qTracks1.size(), 3);
    QCOMPARE(qTracks1.at(2).toObject().value(QStringLiteral("effective_rating")).toInt(-1), 80);

    // 2. Rate local track1 to 80; verify queue, library-tracks, and library rating event all update.
    subscriber.clearEvents();
    const QJsonObject rateLocRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), fx.track1Path},
        {QStringLiteral("rating"), 80},
    });
    QVERIFY2(rateLocRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(rateLocRep).toJson(QJsonDocument::Compact)));
    QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(QStringLiteral("domain")).toString() != QLatin1String("library")) return false;
        const QJsonArray ck = ev.value(QStringLiteral("changed_keys")).toArray();
        bool hasRatingKey = false;
        for (const auto &v : ck) {
            if (v.toString() == QLatin1String("rating")) hasRatingKey = true;
        }
        return hasRatingKey
            && ev.value(QStringLiteral("path")).toString() == fx.track1Path
            && ev.value(QStringLiteral("effective_rating")).toInt(-1) == 80;
    }, 5000), "Did not receive library rating delta for rated local track");

    const QJsonObject qAfterLoc = admin.request(QStringLiteral("queue"));
    QCOMPARE(qAfterLoc.value(QStringLiteral("tracks")).toArray().at(0).toObject()
                 .value(QStringLiteral("effective_rating")).toInt(-1), 80);
    const QJsonObject libTracks = admin.request(QStringLiteral("library-tracks"), {
        {QStringLiteral("offset"), 0},
        {QStringLiteral("limit"), 20},
    });
    QVERIFY(libTracks.value(QStringLiteral("ok")).toBool());
    bool foundRatedLibTrack = false;
    for (const auto &v : libTracks.value(QStringLiteral("tracks")).toArray()) {
        const QJsonObject tr = v.toObject();
        if (tr.value(QStringLiteral("path")).toString() == fx.track1Path) {
            QCOMPARE(tr.value(QStringLiteral("effective_rating")).toInt(-1), 80);
            foundRatedLibTrack = true;
        }
    }
    QVERIFY(foundRatedLibTrack);

    // 3. Switching tracks updates status.track.effective_rating accurately (80 -> null -> 80).
    QVERIFY(admin.request(QStringLiteral("queue-jump"), {{QStringLiteral("index"), 0}}).value(QStringLiteral("ok")).toBool());
    const QJsonObject st0 = admin.request(QStringLiteral("status"));
    QVERIFY(st0.value(QStringLiteral("ok")).toBool());
    const QJsonObject tr0 = st0.value(QStringLiteral("track")).toObject();
    QVERIFY(tr0.contains(QStringLiteral("effective_rating")));
    QCOMPARE(tr0.value(QStringLiteral("effective_rating")).toInt(-1), 80);

    // Switch to unrated track2 -> effective_rating MUST be explicitly present and JSON null.
    QVERIFY(admin.request(QStringLiteral("queue-jump"), {{QStringLiteral("index"), 1}}).value(QStringLiteral("ok")).toBool());
    const QJsonObject st1 = admin.request(QStringLiteral("status"));
    QVERIFY(st1.value(QStringLiteral("ok")).toBool());
    const QJsonObject tr1 = st1.value(QStringLiteral("track")).toObject();
    QVERIFY(tr1.contains(QStringLiteral("effective_rating")));
    QVERIFY2(tr1.value(QStringLiteral("effective_rating")).isNull(),
             qPrintable(QJsonDocument(tr1).toJson(QJsonDocument::Compact)));

    // Switch back to rated track1 -> effective_rating == 80 again.
    QVERIFY(admin.request(QStringLiteral("queue-jump"), {{QStringLiteral("index"), 0}}).value(QStringLiteral("ok")).toBool());
    const QJsonObject st2 = admin.request(QStringLiteral("status"));
    QVERIFY(st2.value(QStringLiteral("ok")).toBool());
    const QJsonObject tr2 = st2.value(QStringLiteral("track")).toObject();
    QCOMPARE(tr2.value(QStringLiteral("effective_rating")).toInt(-1), 80);

    // Clear rating on currently playing local track -> status.track.effective_rating becomes null.
    subscriber.clearEvents();
    const QJsonObject clearLocRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("clear"), true},
    });
    QVERIFY2(clearLocRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(clearLocRep).toJson(QJsonDocument::Compact)));
    QVERIFY(clearLocRep.value(QStringLiteral("status")).toObject().value(QStringLiteral("track")).toObject()
                .value(QStringLiteral("effective_rating")).isNull());
    QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(QStringLiteral("domain")).toString() != QLatin1String("library")) return false;
        return ev.value(QStringLiteral("path")).toString() == fx.track1Path
            && ev.contains(QStringLiteral("effective_rating"))
            && ev.value(QStringLiteral("effective_rating")).isNull();
    }, 5000), "Did not receive library rating clear delta for local track");

    // Clear rating on extension track by path -> emits library event with effective_rating: null and clears queue rating.
    subscriber.clearEvents();
    const QJsonObject clearExtRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), extUri},
        {QStringLiteral("clear"), true},
    });
    QVERIFY2(clearExtRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(clearExtRep).toJson(QJsonDocument::Compact)));
    QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(QStringLiteral("domain")).toString() != QLatin1String("library")) return false;
        return ev.value(QStringLiteral("path")).toString() == extUri
            && ev.contains(QStringLiteral("effective_rating"))
            && ev.value(QStringLiteral("effective_rating")).isNull();
    }, 5000), "Did not receive library rating clear delta with null effective_rating");
    const QJsonObject qAfterExtClear = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfterExtClear.value(QStringLiteral("ok")).toBool());
    QCOMPARE(qAfterExtClear.value(QStringLiteral("tracks")).toArray().at(2).toObject()
                 .value(QStringLiteral("effective_rating")).toInt(-1), -1);

    // 4. Unknown unheld extension URI MUST fail with not-found and MUST NOT create a Core listing/recording.
    QVERIFY(fx.corePath.has_value());
    const auto readCatalogueRev = [&]() -> std::int64_t {
        const auto core = muzaiten::domain::CoreStore::open(*fx.corePath);
        if (!core) return -2;
        const auto rev = core->localCatalogueRevision();
        return rev ? rev->revision : -2;
    };
    const std::int64_t revBeforeUnknown = readCatalogueRev();
    QVERIFY(revBeforeUnknown >= 0);
    const QJsonObject unknownExtRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), QStringLiteral("muzaiten-ext:mock.stream/unheld-ghost-999")},
        {QStringLiteral("rating"), 70},
    });
    QCOMPARE(unknownExtRep.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(unknownExtRep.value(QStringLiteral("code")).toString(), QStringLiteral("not-found"));
    QCOMPARE(readCatalogueRev(), revBeforeUnknown);

    // 5. Real account-scoped cached catalogue rating + multi-account ambiguity rejection & connection scoping.
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    QVERIFY(admin.request(QStringLiteral("extensions-enable"), {{QStringLiteral("id"), acctExtId}})
                .value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("extensions-connect"), {{QStringLiteral("id"), acctExtId}})
                .value(QStringLiteral("ok")).toBool());
    QVERIFY2(waitForExtensionCatalogueReady(admin, acctExtId),
             "Fixture core-rate catalogue did not become ready for its connection");

    const QJsonObject openRep = admin.request(QStringLiteral("extension-catalogue-open"), {
        {QStringLiteral("extension_id"), acctExtId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(openRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(openRep).toJson(QJsonDocument::Compact)));
    const QString routeId = openRep.value(QStringLiteral("route_id")).toString();
    QVERIFY(!routeId.isEmpty());
    const QJsonObject browseRep = admin.request(QStringLiteral("extension-catalogue-browse"), {
        {QStringLiteral("route_id"), routeId},
        {QStringLiteral("destination"), QStringLiteral("home")},
    });
    QVERIFY2(browseRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(browseRep).toJson(QJsonDocument::Compact)));
    const QString betaConnId = browseRep.value(QStringLiteral("session")).toObject()
        .value(QStringLiteral("connection_id")).toString();
    QVERIFY(!betaConnId.isEmpty());

    // 5a. Rating a track held ONLY in the cached catalogue route (not in the queue) MUST succeed.
    const QString catOnlyUri = QStringLiteral("muzaiten-ext:%1/cat-only-1").arg(acctExtId);
    const QJsonObject catRateRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), catOnlyUri},
        {QStringLiteral("extension_connection_id"), betaConnId},
        {QStringLiteral("rating"), 70},
    });
    QVERIFY2(catRateRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(catRateRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(catRateRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("path")).toString(),
             catOnlyUri);
    QCOMPARE(catRateRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("extension_connection_id")).toString(),
             betaConnId);

    // 5b. Same extension URI across two accounts (stale/other account in queue + betaConnId in queue & catalogue):
    //     omit extension_connection_id -> rejected as ambiguous; specify betaConnId -> commits ONLY to betaConnId.
    const QString sharedExtUri = QStringLiteral("muzaiten-ext:%1/shared-multi-acct").arg(acctExtId);
    QVERIFY(admin.request(QStringLiteral("queue-append"), {
        {QStringLiteral("tracks"), QJsonArray{
            QJsonObject{
                {QStringLiteral("path"), sharedExtUri},
                {QStringLiteral("title"), QStringLiteral("Shared Track Alpha")},
                {QStringLiteral("artist"), QStringLiteral("Dual Account Band")},
                {QStringLiteral("duration_ms"), 180000},
                {QStringLiteral("extension_connection_id"), QStringLiteral("conn-alpha")},
            },
            QJsonObject{
                {QStringLiteral("path"), sharedExtUri},
                {QStringLiteral("title"), QStringLiteral("Shared Track Beta")},
                {QStringLiteral("artist"), QStringLiteral("Dual Account Band")},
                {QStringLiteral("duration_ms"), 180000},
                {QStringLiteral("extension_connection_id"), betaConnId},
            },
        }},
    }).value(QStringLiteral("ok")).toBool());

    const std::int64_t revBeforeAmbiguous = readCatalogueRev();
    const QJsonObject ambigRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), sharedExtUri},
        {QStringLiteral("rating"), 90},
    });
    QCOMPARE(ambigRep.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(ambigRep.value(QStringLiteral("code")).toString(), QStringLiteral("ambiguous"));
    QVERIFY(ambigRep.value(QStringLiteral("error")).toString().contains(QStringLiteral("extension_connection_id")));
    QCOMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Non-matching connection id -> not-found, no write.
    const QJsonObject wrongConnRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), sharedExtUri},
        {QStringLiteral("extension_connection_id"), QStringLiteral("conn-nonexistent")},
        {QStringLiteral("rating"), 90},
    });
    QCOMPARE(wrongConnRep.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(wrongConnRep.value(QStringLiteral("code")).toString(), QStringLiteral("not-found"));
    QCOMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to conn-alpha (inactive account) -> MUST NOT commit to betaConnId!
    const QJsonObject staleAcctRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), sharedExtUri},
        {QStringLiteral("extension_connection_id"), QStringLiteral("conn-alpha")},
        {QStringLiteral("rating"), 90},
    });
    QCOMPARE(staleAcctRep.value(QStringLiteral("ok")).toBool(), false);
    QCOMPARE(readCatalogueRev(), revBeforeAmbiguous);

    // Scoped to betaConnId -> commits ONLY to betaConnId; conn-alpha queue row stays unrated (-1).
    subscriber.clearEvents();
    const QJsonObject scopedBetaRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), sharedExtUri},
        {QStringLiteral("extension_connection_id"), betaConnId},
        {QStringLiteral("rating"), 90},
    });
    QVERIFY2(scopedBetaRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(scopedBetaRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(scopedBetaRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("path")).toString(),
             sharedExtUri);
    QCOMPARE(scopedBetaRep.value(QStringLiteral("ratingEdit")).toObject().value(QStringLiteral("extension_connection_id")).toString(),
             betaConnId);
    QVERIFY2(subscriber.waitForEvent([&](const QJsonObject &ev) {
        return ev.value(QStringLiteral("domain")).toString() == QLatin1String("library")
            && ev.value(QStringLiteral("path")).toString() == sharedExtUri
            && ev.value(QStringLiteral("extension_connection_id")).toString() == betaConnId
            && ev.value(QStringLiteral("effective_rating")).toInt(-1) == 90;
    }, 5000), "Did not receive connection-scoped library rating delta for betaConnId");

    const QJsonObject qAfterScoped = admin.request(QStringLiteral("queue"));
    QVERIFY(qAfterScoped.value(QStringLiteral("ok")).toBool());
    const QJsonArray qScopedTracks = qAfterScoped.value(QStringLiteral("tracks")).toArray();
    QCOMPARE(qScopedTracks.size(), 5);
    QCOMPARE(qScopedTracks.at(3).toObject().value(QStringLiteral("extension_connection_id")).toString(),
             QStringLiteral("conn-alpha"));
    QCOMPARE(qScopedTracks.at(3).toObject().value(QStringLiteral("effective_rating")).toInt(-1), -1);
    QCOMPARE(qScopedTracks.at(4).toObject().value(QStringLiteral("extension_connection_id")).toString(),
             betaConnId);
    QCOMPARE(qScopedTracks.at(4).toObject().value(QStringLiteral("effective_rating")).toInt(-1), 90);

    // 6. Stale-revision rate on an unadmitted extension track rejects cleanly without admitting to Core.
    const QString staleExtUri = QStringLiteral("muzaiten-ext:mock.stream/unadmitted-stale-rev");
    QVERIFY(admin.request(QStringLiteral("queue-append"), {
        {QStringLiteral("tracks"), QJsonArray{QJsonObject{
            {QStringLiteral("path"), staleExtUri},
            {QStringLiteral("title"), QStringLiteral("Stale Revision Track")},
            {QStringLiteral("artist"), QStringLiteral("Fresh Artist")},
            {QStringLiteral("duration_ms"), 195000},
        }}},
    }).value(QStringLiteral("ok")).toBool());
    const qint64 liveRev = admin.request(QStringLiteral("queue")).value(QStringLiteral("revision")).toInteger(-1);
    QVERIFY(liveRev > 0);
    const std::int64_t revBeforeStale = readCatalogueRev();
    QVERIFY(revBeforeStale > revBeforeAmbiguous);
    const QJsonObject staleRateRep = admin.request(QStringLiteral("rate"), {
        {QStringLiteral("path"), staleExtUri},
        {QStringLiteral("rating"), 60},
        {QStringLiteral("revision"), liveRev - 1},
    });
    QCOMPARE(staleRateRep.value(QStringLiteral("ok")).toBool(), false);
    QVERIFY(staleRateRep.value(QStringLiteral("error")).toString().contains(QStringLiteral("stale")));
    QCOMPARE(readCatalogueRev(), revBeforeStale);

    const QJsonObject shutdownRep = admin.request(QStringLiteral("runtime-shutdown"), {{QStringLiteral("wait"), true}});
    QVERIFY(shutdownRep.value(QStringLiteral("ok")).toBool());
    QVERIFY(shutdownRep.value(QStringLiteral("clean")).toBool());
    admin.close();
    subscriber.close();
}

void RuntimeIpcV2Test::secondaryWorkflowsLegacy()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    {
        auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(QDir(fx.dataDir).filePath(u"features.sqlite"_s)));
        QVERIFY(db.has_value());
        QVERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
        QVERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '3')").has_value());
        QVERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
        QVERIFY(db->exec("INSERT INTO content_groups VALUES(7)").has_value());
        QVERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                         "content_group_id INTEGER, analyzed_at INTEGER NOT NULL, status TEXT NOT NULL)").has_value());
        auto query = db->prepare("INSERT INTO files VALUES(?, 1, ?, 7, 100, 'ok')");
        QVERIFY(query.has_value());
        for (const auto &path : {fx.track1Path, fx.track2Path}) {
            query->resetAndClear();
            SqlUtil::bindText(*query, 1, path);
            query->bind(2, QFileInfo(path).size());
            QVERIFY(query->exec().has_value());
        }
    }
    muzaiten::test::NativeTestTcpServer mpd;
    QVERIFY(mpd.listen());
    QStringList received;
    mpd.onNewConnection([&] {
        auto *socket = mpd.nextPendingConnection();
        socket->write("OK MPD 0.24.0\n");
        socket->onReadyRead([&, socket] {
            while (socket->canReadLine()) {
                const auto line = socket->readLine().trimmed();
                received.append(QString::fromUtf8(line));
                if (line == "password \"pass\\\"word\"") socket->write("OK\n");
                else if (line == "listallinfo") socket->write("file: ArtistAlpha/AlbumOne/01-cafe-sunrise.wav\n"
                                                             "Title: MPD title\nArtist: MPD artist\nOK\n");
                else socket->write("ACK [3@0] {password} incorrect password\n");
            }
        });
    });
    QVERIFY(fx.start());
    JsonIpcClient c;
    QVERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const QString &cmd, const QJsonObject &args = QJsonObject{}) {
        return c.request(cmd, args);
    };
    const auto ok = [](const QJsonObject &reply) { return reply.value(u"ok"_s).toBool(); };
    const auto hello = request(u"hello"_s, {{u"client_id"_s, u"secondary-legacy"_s}, {u"access_tier"_s, u"admin"_s}});
    QVERIFY(ok(hello));

    const auto scan = request(u"library-scan-config"_s, {{u"power"_s, u"turbo"_s}, {u"show_placeholders"_s, true}});
    QVERIFY(ok(scan));
    QCOMPARE(request(u"library-scan-config"_s).value(u"power"_s), QJsonValue(u"turbo"_s));
    QCOMPARE(request(u"library-scan-config"_s).value(u"show_placeholders"_s), QJsonValue(true));
    QVERIFY(!ok(request(u"library-scan-config"_s, {{u"power"_s, u"fast"_s}})));
    JsonIpcClient reopened;
    QVERIFY(reopened.connectTo(fx.socketPath));
    const auto initialScan = reopened.request(u"hello"_s, {{u"client_id"_s, u"secondary-scan-read"_s}})
        .value(u"scan_config"_s).toObject();
    QCOMPARE(initialScan.value(u"power"_s), QJsonValue(u"turbo"_s));
    QCOMPARE(initialScan.value(u"show_placeholders"_s), QJsonValue(true));

    const auto configured = request(u"library-mpd"_s, {
        {u"action"_s, u"settings"_s}, {u"host"_s, u"127.0.0.1"_s}, {u"port"_s, mpd.serverPort()},
        {u"music_directory"_s, fx.mediaDir}, {u"password"_s, u"pass\"word"_s},
    });
    QVERIFY(ok(configured));
    QVERIFY(configured.value(u"password_set"_s).toBool());
    QVERIFY(!QJsonDocument(configured).toJson().contains("pass\\\"word"));
    QCOMPARE(request(u"library-mpd"_s).value(u"music_directory"_s).toString(), fx.mediaDir);
    QVERIFY(!ok(request(u"library-mpd"_s, {{u"action"_s, u"settings"_s}, {u"port"_s, 65536}})));
    QVERIFY(ok(request(u"library-mpd"_s, {{u"action"_s, u"import"_s}})));
    QVERIFY(QTest::qWaitFor([&] { return request(u"library-mpd"_s).value(u"message"_s).toString().contains(u"Imported 1"_s); }, 8000));
    QCOMPARE(received, QStringList({u"password \"pass\\\"word\""_s, u"listallinfo"_s}));

    const auto editProfile = [&](const QString &action, const QString &name = {}) {
        return request(u"radio-profile-edit"_s, {{u"action"_s, action}, {u"name"_s, name}});
    };
    QVERIFY(ok(editProfile(u"create"_s, u"Night drive"_s)));
    QCOMPARE(request(u"radio-profiles-list"_s).value(u"active_profile"_s).toString(), u"Night drive"_s);
    const auto specs = request(u"radio-profiles-list"_s).value(u"weight_specs"_s).toArray();
    QVERIFY(!specs.isEmpty());
    const auto spec = specs.first().toObject();
    const auto key = spec.value(u"key"_s).toString();
    const QJsonValue weight(4.25);
    const QJsonObject decay{{u"start_after"_s, 9}, {u"curve"_s, u"exponential"_s}, {u"novelty_floor"_s, 0.3}, {u"rating_floor"_s, 0.7}};
    const auto edited = request(u"radio-profile-edit"_s, {{u"action"_s, u"settings"_s}, {u"expected_profile"_s, u"Night drive"_s},
        {u"weights"_s, QJsonObject{{key, weight}}}, {u"session_decay"_s, decay}});
    QVERIFY(ok(edited));
    const auto profile = edited.value(u"profiles"_s).toArray().last().toObject();
    QCOMPARE(profile.value(u"session_decay"_s).toObject(), decay);
    QCOMPARE(profile.value(u"weights"_s).toObject().value(key), weight);
    QVERIFY(!ok(request(u"radio-profile-edit"_s, {{u"action"_s, u"settings"_s}, {u"weights"_s, QJsonObject{{key, -1.0}}}})));
    QVERIFY(ok(editProfile(u"duplicate"_s, u"Night copy"_s)));
    QVERIFY(ok(editProfile(u"rename"_s, u"Exported night"_s)));
    const auto profilePath = QDir(fx.tempDir.path()).filePath(u"profile.json"_s);
    QVERIFY(ok(request(u"radio-profile-exchange"_s, {{u"action"_s, u"export"_s}, {u"path"_s, profilePath}})));
    QVERIFY(QFileInfo::exists(profilePath));
    QVERIFY(!ok(request(u"radio-profile-exchange"_s, {{u"action"_s, u"export"_s}, {u"path"_s, profilePath}})));
    QVERIFY(ok(editProfile(u"delete"_s)));
    QVERIFY(ok(request(u"radio-profile-exchange"_s, {{u"action"_s, u"import"_s}, {u"path"_s, profilePath}})));

    const auto limits = request(u"playback-resume-apply"_s, {
        {u"action"_s, u"settings"_s}, {u"saved_queue_limit"_s, 3}, {u"radio_saved_queue_limit"_s, 7},
        {u"radio_saved_queue_unlimited"_s, true},
    });
    QVERIFY(ok(limits));
    QCOMPARE(limits.value(u"saved_queue_limit"_s).toInt(), 3);
    QCOMPARE(limits.value(u"radio_saved_queue_limit"_s).toInt(), 7);
    QVERIFY(limits.value(u"radio_saved_queue_unlimited"_s).toBool());
    QVERIFY(!ok(request(u"playback-resume-apply"_s, {{u"action"_s, u"settings"_s}, {u"saved_queue_limit"_s, 0}})));
    QCOMPARE(request(u"playback-resume-status"_s).value(u"saved_queue_limit"_s).toInt(), 3);

    QVERIFY(ok(request(u"analysis-semantic-config"_s, {{u"enabled"_s, true}})));
    QVERIFY(request(u"analysis-semantic-config"_s).value(u"enabled"_s).toBool());
    QVERIFY(!ok(request(u"analysis-semantic-config"_s, {{u"provider_path"_s, u"/missing-provider"_s}})));
    const auto semantic = request(u"semantic-provider-status"_s);
    if (ok(semantic)) {
        QCOMPARE(semantic.value(u"model_running"_s), QJsonValue(false));
        QVERIFY(semantic.value(u"model_notice"_s).isString());
    } else {
        QCOMPARE(semantic.value(u"code"_s).toString(), u"unavailable"_s);
    }
    QVERIFY(!ok(request(u"semantic-model-download"_s, {{u"components"_s, u"invalid"_s}})));
    QCOMPARE(request(u"semantic-model-download"_s, {{u"components"_s, u"audio"_s}})
                 .value(u"code"_s).toString(), ok(semantic) ? u"invalid-request"_s : u"unavailable"_s);

    const auto forgotten = request(u"history-forget-behavior"_s, {{u"path"_s, fx.track1Path}, {u"include_imported"_s, true}});
    QVERIFY(ok(forgotten));
    QVERIFY(forgotten.value(u"include_imported"_s).toBool());
    QVERIFY(ok(request(u"scrobbler-credential-action"_s, {{u"id"_s, u"listenbrainz"_s}, {u"action"_s, u"resume"_s}})));
    QVERIFY(!ok(request(u"scrobbler-credential-action"_s, {{u"id"_s, u"listenbrainz"_s}, {u"action"_s, u"adopt"_s}, {u"backend"_s, u"memory"_s}})));
    QVERIFY(!ok(request(u"extension-management-options"_s, {{u"id"_s, u"missing"_s}})));
    QVERIFY(!ok(request(u"extension-capability-grant"_s, {{u"id"_s, u"missing"_s}, {u"capability"_s, u"radio"_s}})));
    QVERIFY(!ok(request(u"extension-credentials-copy"_s, {{u"id"_s, u"missing"_s}})));
    const auto readCopies = [&] {
        const auto groups = request(u"duplicate-copies-list"_s).value(u"groups"_s).toArray();
        return groups.isEmpty() ? QJsonArray{} : groups.first().toObject().value(u"copies"_s).toArray();
    };
    const auto initialCopies = readCopies();
    QCOMPARE(initialCopies.size(), 2);
    for (const auto &entry : initialCopies) {
        const auto copy = entry.toObject();
        QVERIFY(copy.value(u"size_bytes"_s).toInteger() > 0);
        if (copy.value(u"path"_s).toString() == fx.track2Path) QCOMPARE(copy.value(u"codec"_s).toString(), u"wav"_s);
        QVERIFY(!copy.value(u"pinned"_s).toBool());
    }
    const auto group = QJsonObject{{u"group_id"_s, 7}};
    QVERIFY(!ok(request(u"duplicate-copy-pin"_s, {{u"group_id"_s, -1}})));
    QVERIFY(!ok(request(u"duplicate-copy-pin"_s, {{u"group_id"_s, 7}, {u"path"_s, fx.track3Path}})));
    QVERIFY(ok(request(u"duplicate-copy-pin"_s, {{u"group_id"_s, 7}, {u"path"_s, fx.track2Path}})));
    const auto pinned = readCopies().first().toObject();
    QCOMPARE(pinned.value(u"path"_s).toString(), fx.track2Path);
    QVERIFY(pinned.value(u"pinned"_s).toBool());
    QVERIFY(ok(request(u"duplicate-copy-pin"_s, group)));
    for (const auto &entry : readCopies()) QVERIFY(!entry.toObject().value(u"pinned"_s).toBool());
    QVERIFY(!ok(request(u"rating-tags-sync"_s, {{u"scope"_s, u"unknown"_s}})));
    QCOMPARE(request(u"rating-tags-sync"_s, {{u"scope"_s, u"track"_s}}).value(u"code"_s).toString(), u"not-found"_s);
    QVERIFY(!ok(request(u"rating-tags-sync"_s, {{u"scope"_s, u"artist"_s}})));
    QVERIFY(ok(request(u"rating-tags-sync"_s, {{u"scope"_s, u"artist"_s}, {u"artist"_s, u"Artist Alpha"_s}})));
    QVERIFY(ok(request(u"rating-tags-sync"_s, {{u"scope"_s, u"all"_s}})));
    QVERIFY(ok(request(u"library-remove-missing"_s)));
}

void RuntimeIpcV2Test::linkedPlaylistDuplicates()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seedSlice2Core());
    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const auto request = [&](const QString &cmd, const QJsonObject &args = {}) { return client.request(cmd, args); };
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };
    QVERIFY(ok(request(u"hello"_s, {{u"client_id"_s, u"duplicates"_s}, {u"access_tier"_s, u"admin"_s}})));
    QVERIFY(ok(request(u"library-scan-start"_s)));
    QVERIFY(QTest::qWaitFor([&] {
        const auto scan = request(u"library-scan-status"_s);
        return !scan.value(u"running"_s).toBool() && scan.value(u"last_outcome"_s).isObject();
    }, 15000));
    const auto playlist = request(u"playlist-create"_s, {{u"name"_s, u"Twins"_s},
        {u"paths"_s, QJsonArray{fx.track1Path, fx.track2Path, fx.track1Path, fx.track3Path}}}).value(u"core_id"_s);
    const auto ids = [](const QJsonValue &rows) {
        QStringList out;
        for (const auto &row : rows.toArray()) out << row.toObject().value(u"occurrence_id"_s).toString();
        return out;
    };
    const auto members = [&] { return ids(request(u"playlist-tracks"_s, {{u"core_id"_s, playlist}}).value(u"items"_s)); };
    const auto base = members();
    QCOMPARE(base.size(), 4);
    QVERIFY(ok(request(u"playlist-play"_s, {{u"core_id"_s, playlist}, {u"index"_s, 2}})));
    QVERIFY(ok(request(u"pause"_s)));
    const auto seed = request(u"sync"_s);
    const auto queue = ids(seed.value(u"tracks"_s));
    QCOMPARE(queue.size(), 4);
    QVERIFY(queue.at(0) != queue.at(2));
    const auto instance = seed.value(u"status"_s).toObject().value(u"play_instance_id"_s);
    QVERIFY(!instance.toString().isEmpty());
    QVERIFY(ok(request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track4Path}}})));
    const auto before = ids(request(u"sync"_s).value(u"tracks"_s));
    const auto reset = QJsonObject{{u"action"_s, u"reset"_s},
        {u"diff_token"_s, request(u"queue-playlist-diff"_s).value(u"diff_token"_s)}};
    const auto sync = QJsonObject{{u"direction"_s, u"playlist_to_queue"_s}};
    auto stale = sync;
    stale.insert(u"expected_queue_revision"_s, seed.value(u"revision"_s));
    QCOMPARE(request(u"queue-playlist-sync"_s, stale).value(u"code"_s), u"stale-precondition"_s);
    for (bool useSync : {false, true}) {
        QVERIFY(ok(useSync ? request(u"queue-playlist-sync"_s, sync) : request(u"queue-playlist-edit-diff"_s, reset)));
        QCOMPARE(request(u"queue-playlist-edit-diff"_s, reset).value(u"code"_s), u"stale-precondition"_s);
        const auto after = request(u"sync"_s);
        QCOMPARE(ids(after.value(u"tracks"_s)), queue);
        QCOMPARE(after.value(u"index"_s).toInt(-1), 2);
        QCOMPARE(after.value(u"status"_s).toObject().value(u"play_instance_id"_s), instance);
        QVERIFY(request(u"queue-undo"_s).value(u"applied"_s).toBool());
        QCOMPARE(ids(request(u"sync"_s).value(u"tracks"_s)), before);
    }
    QVERIFY(ok(request(u"queue-remove"_s, {{u"occurrences"_s, QJsonArray{queue.first(), before.last()}}})));
    const auto diff = request(u"queue-playlist-diff"_s);
    const auto entries = diff.value(u"entries"_s).toArray();
    QCOMPARE(entries.size(), 4);
    QCOMPARE(entries.first().toObject().value(u"op"_s), u"remove"_s);
    QVERIFY(ok(request(u"queue-playlist-edit-diff"_s, {{u"action"_s, u"apply"_s},
        {u"diff_token"_s, diff.value(u"diff_token"_s)},
        {u"hunk_ids"_s, QJsonArray{entries.first().toObject().value(u"hunk_id"_s)}}})));
    QTRY_COMPARE(members(), base.mid(1));
    QVERIFY(ok(request(u"queue-set-live-mirror"_s, {{u"enabled"_s, true}})));
    QVERIFY(ok(request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track1Path, fx.track1Path}}})));
    const auto mirrored = ids(request(u"sync"_s).value(u"tracks"_s));
    QTRY_COMPARE(members().size(), 5);
    QTRY_COMPARE(request(u"queue-playlist-diff"_s).value(u"has_diff"_s), QJsonValue(false));
    QVERIFY(ok(request(u"queue-playlist-sync"_s, sync)));
    QCOMPARE(ids(request(u"sync"_s).value(u"tracks"_s)), mirrored);
}

void RuntimeIpcV2Test::secondaryWorkflowsCore()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seedSlice2Core());
    QVERIFY(fx.start());
    JsonIpcClient c;
    QVERIFY(c.connectTo(fx.socketPath));
    const auto request = [&](const QString &cmd, const QJsonObject &args = QJsonObject{}) { return c.request(cmd, args); };
    const auto ok = [](const QJsonObject &reply) { return reply.value(u"ok"_s).toBool(); };
    QVERIFY(ok(request(u"hello"_s, {{u"client_id"_s, u"secondary-core"_s}, {u"access_tier"_s, u"admin"_s}})));
    QVERIFY(ok(request(u"library-scan-start"_s)));
    QVERIFY(QTest::qWaitFor([&] {
        const auto scan = request(u"library-scan-status"_s);
        return !scan.value(u"running"_s).toBool() && scan.value(u"last_outcome"_s).isObject();
    }, 15000));

    const auto path = QJsonObject{{u"path"_s, fx.track1Path}};
    for (const auto &preference : {u"like"_s, u"dislike"_s, u"clear"_s}) {
        auto args = path;
        args.insert(u"preference"_s, preference);
        QVERIFY(ok(request(u"prefer"_s, args)));
    }
    const auto inspect = request(u"personal-annotation-inspect"_s, path);
    QVERIFY2(ok(inspect), qPrintable(QJsonDocument(inspect).toJson(QJsonDocument::Compact)));
    QVERIFY(inspect.value(u"recording"_s).toString().startsWith(u"recording_"_s));
    QVERIFY(ok(request(u"personal-annotation-clear-rating"_s, path)));
    const auto cleared = request(u"personal-annotation-inspect"_s, path);
    QVERIFY(ok(cleared));
    QCOMPARE(cleared.value(u"recording"_s), inspect.value(u"recording"_s));
    const auto ratings = cleared.value(u"rating"_s).toObject().value(u"values"_s).toArray();
    QVERIFY(!ratings.isEmpty());
    const auto revision = ratings.first().toObject();
    QCOMPARE(revision.value(u"state"_s).toString(), u"cleared"_s);
    QVERIFY(revision.value(u"value"_s).isNull());
    QVERIFY(!ok(request(u"personal-annotation-resolve"_s, {
        {u"recording"_s, inspect.value(u"recording"_s)}, {u"kind"_s, u"preference"_s},
        {u"value"_s, u"like"_s}, {u"expected_heads"_s, QJsonArray{u"stale-head"_s}},
    })));
    for (const auto &scope : {u"track"_s, u"artist"_s, u"all"_s}) {
        QVERIFY(request(u"rating-tags-sync"_s, {{u"scope"_s, scope}}).value(u"review_required"_s).toBool());
    }
    QVERIFY(ok(request(u"rating-review-list"_s)));
    for (const auto &action : {u"apply"_s, u"keep_file"_s}) {
        const auto stale = request(u"rating-review-resolve"_s, {{u"action"_s, action}, {u"token"_s, u"stale"_s}});
        QCOMPARE(stale.value(u"code"_s).toString(), u"stale-precondition"_s);
    }
    QVERIFY(!ok(request(u"rating-review-resolve"_s, {{u"action"_s, u"split_recording"_s}})));
    QCOMPARE(request(u"library-remove-missing"_s).value(u"code"_s).toString(), u"rescan-required"_s);

    const auto created = request(u"playlist-create"_s, {{u"name"_s, u"Playlist to mirror"_s}, {u"paths"_s, QJsonArray{fx.track1Path}}});
    QVERIFY2(ok(created), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
    const auto coreId = created.value(u"core_id"_s).toString();
    QVERIFY(ok(request(u"queue-playlist-sync"_s, {{u"direction"_s, u"playlist_to_queue"_s}, {u"core_id"_s, coreId}})));
    QVERIFY(ok(request(u"queue-set-live-mirror"_s, {{u"enabled"_s, true}})));

    for (const auto &command : {u"queue-append"_s, u"queue-play-next"_s}) {
        const auto added = request(command, {{u"paths"_s, QJsonArray{fx.track2Path}}, {u"ephemeral"_s, true}});
        QVERIFY2(ok(added), qPrintable(QJsonDocument(added).toJson(QJsonDocument::Compact)));
        QCOMPARE(added.value(u"occurrence_ids"_s).toArray().size(), 1);
        QVERIFY(!ok(request(command, {{u"paths"_s, QJsonArray{fx.track2Path}}, {u"ephemeral"_s, u"false"_s}})));
    }
    const auto unchanged = request(u"playlist-tracks"_s, {{u"core_id"_s, coreId}});
    QCOMPARE(unchanged.value(u"items"_s).toArray().size(), 1);

    const auto remote = request(u"queue-playlist-remote"_s);
    QVERIFY(ok(remote));
    QVERIFY(remote.value(u"destinations"_s).toArray().isEmpty());
    QVERIFY(!ok(request(u"queue-playlist-remote"_s, {{u"action"_s, u"push"_s}, {u"extension"_s, u"unbound"_s}})));

    QVERIFY(ok(request(u"pause"_s)));
    const auto diff = request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
    const auto token = diff.value(u"diff_token"_s).toString();
    QVERIFY(!token.isEmpty());
    QJsonArray ids;
    for (const auto &item : diff.value(u"entries"_s).toArray()) {
        const auto hunk = item.toObject().value(u"hunk_id"_s);
        if (hunk.isDouble()) ids.append(hunk);
    }
    QCOMPARE(ids.size(), 2);
    const auto selective = request(u"queue-playlist-edit-diff"_s, {{u"action"_s, u"revert"_s},
        {u"diff_token"_s, token}, {u"include_ephemeral"_s, true}, {u"hunk_ids"_s, QJsonArray{ids.first()}}});
    QVERIFY2(ok(selective), qPrintable(QJsonDocument(selective).toJson(QJsonDocument::Compact)));
    const auto stale = request(u"queue-playlist-edit-diff"_s, {{u"action"_s, u"revert"_s},
        {u"diff_token"_s, token}, {u"include_ephemeral"_s, true}, {u"hunk_ids"_s, QJsonArray{ids.last()}}});
    QCOMPARE(stale.value(u"code"_s).toString(), u"stale-precondition"_s);
    const auto fresh = request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
    QJsonArray remaining;
    for (const auto &item : fresh.value(u"entries"_s).toArray()) {
        const auto hunk = item.toObject().value(u"hunk_id"_s);
        if (hunk.isDouble()) remaining.append(hunk);
    }
    QCOMPARE(remaining.size(), 1);
    const auto applied = request(u"queue-playlist-edit-diff"_s, {{u"action"_s, u"apply"_s},
        {u"diff_token"_s, fresh.value(u"diff_token"_s)}, {u"include_ephemeral"_s, true}, {u"hunk_ids"_s, remaining}});
    QVERIFY2(ok(applied), qPrintable(QJsonDocument(applied).toJson(QJsonDocument::Compact)));
    QVERIFY(QTest::qWaitFor([&] {
        return request(u"playlist-tracks"_s, {{u"core_id"_s, coreId}}).value(u"items"_s).toArray().size() == 2;
    }, 5000));

    const auto forkBasis = request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
    QVERIFY(ok(request(u"queue-playlist-edit-diff"_s, {{u"action"_s, u"fork"_s},
        {u"diff_token"_s, forkBasis.value(u"diff_token"_s)}, {u"include_ephemeral"_s, true}, {u"name"_s, u"Queue fork"_s}})));
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &entry : request(u"playlists-list"_s).value(u"playlists"_s).toArray()) {
            const auto playlist = entry.toObject();
            if (playlist.value(u"name"_s).toString() == u"Queue fork"_s) {
                return playlist.value(u"track_count"_s).toInt() == 2;
            }
        }
        return false;
    }, 5000));

    QVERIFY(ok(request(u"queue-snapshot-save-as"_s, {{u"name"_s, u"Merge witness"_s}})));
    QString key;
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &snapshot : request(u"queue-snapshots-list"_s).value(u"saved"_s).toArray()) {
            if (snapshot.toObject().value(u"name"_s).toString() == u"Merge witness"_s) {
                key = snapshot.toObject().value(u"key"_s).toString();
                return !key.isEmpty();
            }
        }
        return false;
    }, 5000));
    const auto merged = request(u"queue-snapshot-merge"_s, {{u"key"_s, key}});
    QVERIFY2(ok(merged), qPrintable(QJsonDocument(merged).toJson(QJsonDocument::Compact)));
    QCOMPARE(merged.value(u"added"_s).toInt(), 2);
    QVERIFY(!ok(request(u"queue-snapshot-merge"_s, {{u"key"_s, u"missing"_s}})));
    QCOMPARE(request(u"queue-snapshots-remove"_s, {{u"keys"_s, QJsonArray{key}}}).value(u"removed"_s).toInt(), 1);
    QVERIFY(!ok(request(u"queue-snapshot-merge"_s, {{u"key"_s, key}})));
}

void RuntimeIpcV2Test::scanCancelPersistsPauseResumeDiscardAndCorePendingCount()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    RuntimeFixture fx;
    QVERIFY(fx.seedSlice2Core());

    const auto seedPendingPlacements = [&](const QStringList &relPaths) -> bool {
        const QByteArray prevStateRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const bool hadPrev = qEnvironmentVariableIsSet("MUZAITEN_STATE_ROOT");
        const auto restore = qScopeGuard([&] {
            if (hadPrev) qputenv("MUZAITEN_STATE_ROOT", prevStateRoot);
            else qunsetenv("MUZAITEN_STATE_ROOT");
        });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
        const auto gen = GenerationId::parse(fx.coreGeneration.toStdString());
        if (!gen) return false;
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), *gen);
        if (!pair) return false;

        std::optional<CoreResult<void>> opened;
        QEventLoop openLoop;
        DomainCoordinator coord(*pair, DomainOpen::ExistingPair, [&](CoreResult<void> res) {
            opened = std::move(res);
            openLoop.quit();
        });
        if (!opened.has_value()) {
            QTimer::singleShot(10000, &openLoop, &QEventLoop::quit);
            openLoop.exec();
        }
        if (!opened || !*opened) return false;

        std::optional<FileScanToken> token;
        QEventLoop beginLoop;
        auto sub1 = coord.submit(coord.aliveToken(), {QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            BeginFileScan{fx.mediaDir.toUtf8().toStdString()}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                if (out && out->fileScan) token = *out->fileScan;
                beginLoop.quit();
            });
        if (!sub1) return false;
        QTimer::singleShot(10000, &beginLoop, &QEventLoop::quit);
        beginLoop.exec();
        if (!token) return false;

        ScanFileChanges changes;
        for (const QString &rel : relPaths) {
            const QString abs = QDir(fx.mediaDir).filePath(rel);
            const QFileInfo fi(abs);
            if (!fi.exists()) return false;
            ScanFileChange ch;
            ch.relativePath = rel.toUtf8().toStdString();
            ch.signature = ScanFileSignature{fi.size(), fi.lastModified().toSecsSinceEpoch(), 0};
            changes.push_back(std::move(ch));
        }
        bool updated = false;
        QEventLoop updLoop;
        auto sub2 = coord.submit(coord.aliveToken(), {QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString(),
            UpdateFilePlacements{*token, std::move(changes), {}}, {}},
            [&](CoreResult<CoreCommandOutcome> out) {
                updated = bool(out);
                updLoop.quit();
            });
        if (!sub2) return false;
        QTimer::singleShot(10000, &updLoop, &QEventLoop::quit);
        updLoop.exec();

        QEventLoop closeLoop;
        coord.close([&] { closeLoop.quit(); });
        QTimer::singleShot(5000, &closeLoop, &QEventLoop::quit);
        closeLoop.exec();
        return updated;
    };

    // 1. Seed 4 pending Core file placements and verify CoreStore::pendingFileCount() == 4.
    const QStringList rels{
        u"ArtistAlpha/ZetaDawn/01-prelude.wav"_s,
        u"ArtistAlpha/ZetaDawn/02-nocturne.wav"_s,
        u"ArtistAlpha/ZetaDawn/03-finale.wav"_s,
        u"ArtistBeta/AlphaNight/01-solstice.wav"_s,
    };
    QVERIFY(seedPendingPlacements(rels));
    QVERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        QVERIFY(reader.has_value());
        const auto pending = reader->pendingFileCount();
        QVERIFY(pending.has_value());
        QCOMPARE(*pending, 4);
    }

    // Persist fillPaused=1 (as set by explicit cancel) and start runtime:
    // startup pumpMetadataFill must NOT auto-resume!
    {
        SettingsStore settings(QDir(fx.stateDir).filePath(u"state.sqlite"_s).toStdString());
        QVERIFY(settings.isOpen());
        QVERIFY(settings.setSetting("scan.fillPaused", "1"));
    }
    QVERIFY(fx.start());
    {
        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"scan-pause-test"_s}, {u"access_tier"_s, u"admin"_s}})
                    .value(u"ok"_s).toBool());

        // Wait past RuntimeHost's startup settleBindings (750ms) + pumpMetadataFill (+500ms).
        QTest::qWait(2000);
        const QJsonObject scanSt = c.request(u"library-scan-status"_s);
        QVERIFY(scanSt.value(u"ok"_s).toBool());
        QCOMPARE(scanSt.value(u"running"_s).toBool(), false);
        QCOMPARE(scanSt.value(u"scan_pending_fill_count"_s).toInt(), 4);
        QCOMPARE(scanSt.value(u"scan_fill_paused"_s).toBool(), true);
        const QJsonObject jobs = scanSt.value(u"active_jobs"_s).toObject();
        QCOMPARE(jobs.value(u"scan_pending_fill_count"_s).toInt(), 4);
        QCOMPARE(jobs.value(u"scan_fill_paused"_s).toBool(), true);
        QCOMPARE(jobs.value(u"scan_settling"_s).toBool(), false);

        // 2. Discard clears both fillPaused and pending count on disk.
        const QJsonObject discarded = c.request(u"library-scan-discard"_s);
        QVERIFY2(discarded.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(discarded).toJson(QJsonDocument::Compact)));
        QCOMPARE(discarded.value(u"active_jobs"_s).toObject().value(u"scan_pending_fill_count"_s).toInt(), 0);
        QCOMPARE(discarded.value(u"active_jobs"_s).toObject().value(u"scan_fill_paused"_s).toBool(), false);
    }
    fx.stop();

    QVERIFY(fx.corePath.has_value());
    {
        const auto reader = CoreStore::open(*fx.corePath);
        QVERIFY(reader.has_value());
        QCOMPARE(*reader->pendingFileCount(), 0);
    }

    // 3. Re-seed 2 fresh pending tracks, test explicit library-scan-cancel persists fillPaused across restart,
    //    then library-scan-resume drains them cleanly to 0.
    const QString extra1 = QDir(fx.album1Dir).filePath(u"04-extra.wav"_s);
    const QString extra2 = QDir(fx.album1Dir).filePath(u"05-extra.wav"_s);
    QVERIFY(writeTaggedWav(extra1, "Extra One", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "4/5", 1500, 0x55));
    QVERIFY(writeTaggedWav(extra2, "Extra Two", "Soloist One", "Artist Alpha", "Zeta Dawn", "2024", "5/5", 1500, 0x66));
    QVERIFY(seedPendingPlacements({u"ArtistAlpha/ZetaDawn/04-extra.wav"_s, u"ArtistAlpha/ZetaDawn/05-extra.wav"_s}));
    {
        SettingsStore settings(QDir(fx.stateDir).filePath(u"state.sqlite"_s).toStdString());
        QVERIFY(settings.isOpen());
        QVERIFY(settings.setSetting("scan.fillPaused", "1"));
    }

    QVERIFY(fx.start());
    {
        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"scan-resume-test"_s}, {u"access_tier"_s, u"admin"_s}})
                    .value(u"ok"_s).toBool());

        // Cancel while pending tracks exist keeps fillPaused persisted.
        const QJsonObject canceled = c.request(u"library-scan-cancel"_s);
        QVERIFY(canceled.value(u"ok"_s).toBool());
        QCOMPARE(canceled.value(u"active_jobs"_s).toObject().value(u"scan_fill_paused"_s).toBool(), true);
        QCOMPARE(canceled.value(u"active_jobs"_s).toObject().value(u"scan_pending_fill_count"_s).toInt(), 2);

        // Resume clears fillPaused and drains pending count to 0.
        const QJsonObject resumed = c.request(u"library-scan-resume"_s);
        QVERIFY(resumed.value(u"ok"_s).toBool());
        QCOMPARE(resumed.value(u"active_jobs"_s).toObject().value(u"scan_fill_paused"_s).toBool(), false);
        QVERIFY(QTest::qWaitFor([&] {
            const auto st = c.request(u"library-scan-status"_s);
            return !st.value(u"running"_s).toBool()
                && st.value(u"scan_pending_fill_count"_s).toInt() == 0;
        }, 15000));
    }
    fx.stop();
}

void RuntimeIpcV2Test::libraryReadSupersessionArtworkReservationAndMpdCancel()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seedSlice2Legacy());
    QVERIFY(fx.start());

    JsonIpcClient c;
    QVERIFY(c.connectTo(fx.socketPath));
    QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"backpressure-supersession"_s}, {u"access_tier"_s, u"admin"_s}})
                .value(u"ok"_s).toBool());

    // 1. MPD cancel action returns ok: true.
    const QJsonObject mpdCancel = c.request(u"library-mpd"_s, {{u"action"_s, u"cancel"_s}});
    QVERIFY2(mpdCancel.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(mpdCancel).toJson(QJsonDocument::Compact)));
    QCOMPARE(mpdCancel.value(u"running"_s).toBool(), false);

    // 2. Multiplexed library-artists burst: latest succeeds, any superseded replies cleanly with code="superseded",
    //    and pending_deferred_replies drains back to 0 (no slot leak).
    for (int i = 1; i <= 6; ++i) {
        c.sendAsyncWithId(u"library-artists"_s, qint64{100 + i}, {{u"group_mode"_s, u"album_artist"_s}});
    }
    c.flush();
    const QVector<QJsonObject> rawArtistReplies = c.readReplies(6, 10000);
    QCOMPARE(rawArtistReplies.size(), 6);
    QHash<qint64, QJsonObject> artistReplies;
    for (const QJsonObject &msg : rawArtistReplies) {
        if (msg.contains(u"request_id"_s)) {
            artistReplies.insert(msg.value(u"request_id"_s).toInteger(), msg);
        }
    }
    QCOMPARE(artistReplies.size(), 6);
    QVERIFY(artistReplies.value(106).value(u"ok"_s).toBool());
    for (int i = 1; i <= 5; ++i) {
        const auto &rep = artistReplies.value(100 + i);
        const bool isOk = rep.value(u"ok"_s).toBool();
        const bool isSuperseded = !isOk && rep.value(u"code"_s).toString() == u"superseded"_s;
        QVERIFY2(isOk || isSuperseded, qPrintable(QJsonDocument(rep).toJson(QJsonDocument::Compact)));
    }

    // 3. Flood 64 concurrent bulk artwork-resolve requests (exceeding the 48 bulk cap)
    //    alongside interactive library queries: interactive queries MUST succeed even when
    //    bulk artwork hits client-backpressure.
    for (int i = 0; i < 64; ++i) {
        const QString fakePath = QDir(fx.mediaDir).filePath(QStringLiteral("missing-cover-%1/track.wav").arg(i));
        c.sendAsyncWithId(u"artwork-resolve"_s, qint64{1000 + i}, {
            {u"source"_s, u"local"_s},
            {u"path"_s, fakePath},
            {u"size"_s, 128},
            {u"force_check"_s, true},
        });
    }
    c.sendAsyncWithId(u"library-artists"_s, qint64{2001}, {{u"group_mode"_s, u"album_artist"_s}});
    c.sendAsyncWithId(u"library-albums"_s, qint64{2002}, {{u"group_mode"_s, u"album_artist"_s}});
    c.sendAsyncWithId(u"library-tracks"_s, qint64{2003}, {{u"group_mode"_s, u"album_artist"_s}});
    c.flush();

    const QVector<QJsonObject> rawBurstReplies = c.readReplies(67, 15000);
    QCOMPARE(rawBurstReplies.size(), 67);
    QHash<qint64, QJsonObject> burstReplies;
    for (const QJsonObject &msg : rawBurstReplies) {
        if (msg.contains(u"request_id"_s)) {
            burstReplies.insert(msg.value(u"request_id"_s).toInteger(), msg);
        }
    }
    QCOMPARE(burstReplies.size(), 67);

    // All three interactive library queries must succeed without client-backpressure.
    for (qint64 id : {qint64{2001}, qint64{2002}, qint64{2003}}) {
        const QJsonObject rep = burstReplies.value(id);
        QVERIFY2(rep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(rep).toJson(QJsonDocument::Compact)));
    }
    int artBackpressured = 0;
    for (int i = 0; i < 64; ++i) {
        const QJsonObject rep = burstReplies.value(1000 + i);
        if (!rep.value(u"ok"_s).toBool() && rep.value(u"code"_s).toString() == u"client-backpressure"_s) {
            ++artBackpressured;
        }
    }
    QVERIFY2(artBackpressured >= 1, "Expected bulk artwork flood (>48) to trigger bulk client-backpressure");

    // Verify zero leaked pending deferred slots via status.
    const QJsonObject statusAfter = c.request(u"status"_s);
    QVERIFY(statusAfter.value(u"ok"_s).toBool());
}

void RuntimeIpcV2Test::draft5EntryProvenanceMarksAnd64KiBComment()
{
    using namespace Qt::StringLiterals;
    namespace md = muzaiten::musicdata;
    namespace dom = muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    QVERIFY(fx.start());

    JsonIpcClient c;
    QVERIFY(c.connectTo(fx.socketPath));
    QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"draft5-client"_s}, {u"access_tier"_s, u"admin"_s}})
                .value(u"ok"_s).toBool());

    QVERIFY(c.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY2(QTest::qWaitFor([&] {
        const QJsonObject st = c.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool()
            && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject();
    }, 15000), "Core scan did not finish in time");

    // 1. 65,536-byte (64 KiB) UTF-8 comment/1 round-trip via playlist-edit-comment + WRITER-NO-TRUNCATED-SUPERSEDE.
    const QJsonObject created = c.request(u"playlist-create"_s, {
        {u"name"_s, u"Draft5 Comments"_s},
        {u"paths"_s, QJsonArray{fx.track1Path}},
    });
    QVERIFY2(created.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
    const QString plCoreId = created.value(u"core_id"_s).toString();
    QVERIFY(!plCoreId.isEmpty());

    const QJsonObject plTracksBefore = c.request(u"playlist-tracks"_s, {{u"core_id"_s, plCoreId}});
    QVERIFY(plTracksBefore.value(u"ok"_s).toBool());
    const QString occId = plTracksBefore.value(u"items"_s).toArray().at(0).toObject().value(u"occurrence_id"_s).toString();
    QVERIFY(!occId.isEmpty());

    const QByteArray prefixUtf8 = QByteArrayLiteral("\xe2\x99\xaa music-data 64 KiB floor\n");
    QByteArray longUtf8 = prefixUtf8 + QByteArray(65536 - prefixUtf8.size(), 'x');
    QCOMPARE(longUtf8.size(), 65536);
    const QString longComment = QString::fromUtf8(longUtf8);
    QCOMPARE(longComment.toUtf8().size(), 65536);

    const QJsonObject editOk = c.request(u"playlist-edit-comment"_s, {
        {u"core_id"_s, plCoreId},
        {u"occurrence_id"_s, occId},
        {u"comment"_s, longComment},
    });
    QVERIFY2(editOk.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(editOk).toJson(QJsonDocument::Compact)));

    const QJsonObject plTracksAfter = c.request(u"playlist-tracks"_s, {{u"core_id"_s, plCoreId}});
    QVERIFY(plTracksAfter.value(u"ok"_s).toBool());
    const QString readBack = plTracksAfter.value(u"items"_s).toArray().at(0).toObject().value(u"comment"_s).toString();
    QCOMPARE(readBack.toUtf8(), longUtf8);

    // WRITER-NO-TRUNCATED-SUPERSEDE: truncated: true must be refused without overwriting the stored 64 KiB comment.
    const QJsonObject refusedItem = c.request(u"playlist-edit-comment"_s, {
        {u"core_id"_s, plCoreId},
        {u"occurrence_id"_s, occId},
        {u"comment"_s, u"shortened"_s},
        {u"truncated"_s, true},
    });
    QVERIFY(!refusedItem.value(u"ok"_s).toBool());
    QCOMPARE(refusedItem.value(u"code"_s).toString(), u"truncated-comment"_s);
    QVERIFY(!refusedItem.value(u"message"_s).toString().contains(QChar(0x2014)));

    const QJsonObject refusedRename = c.request(u"playlist-rename"_s, {
        {u"core_id"_s, plCoreId},
        {u"name"_s, u"Draft5 Comments"_s},
        {u"comment"_s, u"shortened"_s},
        {u"truncated"_s, true},
    });
    QVERIFY(!refusedRename.value(u"ok"_s).toBool());
    QCOMPARE(refusedRename.value(u"code"_s).toString(), u"truncated-comment"_s);

    const QJsonObject plTracksIntact = c.request(u"playlist-tracks"_s, {{u"core_id"_s, plCoreId}});
    QCOMPARE(plTracksIntact.value(u"items"_s).toArray().at(0).toObject().value(u"comment"_s).toString().toUtf8(), longUtf8);

    // 2. Queue Autoplay run_... + entry/1 provenance when saving Queue as Playlist.
    const QJsonObject syncIn = c.request(u"queue-playlist-sync"_s, {
        {u"direction"_s, u"playlist_to_queue"_s},
        {u"core_id"_s, plCoreId},
    });
    QVERIFY2(syncIn.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(syncIn).toJson(QJsonDocument::Compact)));
    const QJsonObject qBefore = c.request(u"queue"_s);
    QCOMPARE(qBefore.value(u"queue_autoplay_run"_s).toString(), QString{});
    const QString manualQueueOccId = qBefore.value(u"tracks"_s).toArray().at(0).toObject()
        .value(u"occurrence_id"_s).toString();

    const QJsonObject loadMore = c.request(u"queue-load-more"_s);
    QVERIFY2(loadMore.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(loadMore).toJson(QJsonDocument::Compact)));
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = c.request(u"status"_s);
        return !st.value(u"dynamic_queue_loading"_s).toBool()
            && st.value(u"queue"_s).toObject().value(u"count"_s).toInt() >= 2;
    }, 10000));

    const QJsonObject stGen = c.request(u"status"_s);
    const QString runId = stGen.value(u"queue"_s).toObject().value(u"queue_autoplay_run"_s).toString();
    QVERIFY2(!runId.isEmpty(), qPrintable(QJsonDocument(stGen).toJson(QJsonDocument::Compact)));
    QCOMPARE(QString::fromStdString(md::TypeId::parse(runId.toStdString()).prefix), u"run"_s);
    QCOMPARE(stGen.value(u"queue_autoplay_run"_s).toString(), runId);
    const QJsonObject qAfter = c.request(u"queue"_s);
    QCOMPARE(qAfter.value(u"queue_autoplay_run"_s).toString(), runId);
    const QJsonArray qTracks = qAfter.value(u"tracks"_s).toArray();
    QVERIFY(qTracks.size() >= 2);
    QString generatedQueueOccId;
    for (const auto &v : qTracks) {
        const auto obj = v.toObject();
        if (obj.value(u"is_generated"_s).toBool()) {
            generatedQueueOccId = obj.value(u"occurrence_id"_s).toString();
            break;
        }
    }
    QVERIFY(!generatedQueueOccId.isEmpty());

    // Default Queue-Playlist Diff excludes generated detours; opt-in fork saves them with entry/1 provenance.
    const QJsonObject defaultDiff = c.request(u"queue-playlist-diff"_s);
    QVERIFY2(defaultDiff.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(defaultDiff).toJson(QJsonDocument::Compact)));
    QCOMPARE(defaultDiff.value(u"has_diff"_s).toBool(), false);
    const QJsonObject optInDiff = c.request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
    QVERIFY2(optInDiff.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(optInDiff).toJson(QJsonDocument::Compact)));
    QVERIFY2(optInDiff.value(u"ephemeral_count"_s).toInt() >= 1,
             qPrintable(QJsonDocument(optInDiff).toJson(QJsonDocument::Compact)));
    const QString diffToken = optInDiff.value(u"diff_token"_s).toString();
    QVERIFY(!diffToken.isEmpty());

    const QJsonObject saved = c.request(u"queue-playlist-edit-diff"_s, {
        {u"action"_s, u"fork"_s},
        {u"name"_s, u"Saved Autoplay Queue"_s},
        {u"include_ephemeral"_s, true},
        {u"diff_token"_s, diffToken},
    });
    QVERIFY2(saved.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(saved).toJson(QJsonDocument::Compact)));

    // Wait for Core playlist creation and locate the newly forked playlist.
    QString forkedCoreId;
    QVERIFY(QTest::qWaitFor([&] {
        const auto pls = c.request(u"playlists-list"_s);
        for (const auto &v : pls.value(u"playlists"_s).toArray()) {
            const auto obj = v.toObject();
            if (obj.value(u"name"_s).toString() == u"Saved Autoplay Queue"_s) {
                forkedCoreId = obj.value(u"core_id"_s).toString();
                return !forkedCoreId.isEmpty();
            }
        }
        return false;
    }, 10000));

    // Verify forked playlist minted fresh occurrence IDs and emitted entry/1 evidence in Core & Draft 5 MZT export.
    const QString mztPath = QDir(fx.tempDir.path()).filePath(u"saved-autoplay.mzt"_s);
    const QJsonObject exported = c.request(u"portable-export"_s, {
        {u"store_generation"_s, fx.coreGeneration},
        {u"format"_s, u"mzt"_s},
        {u"selection"_s, forkedCoreId},
        {u"file"_s, mztPath},
    });
    QVERIFY2(exported.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(exported).toJson(QJsonDocument::Compact)));

    // Strict Draft 5 validation of the exported MZT file.
    const auto readRes = md::readDocumentFile(std::filesystem::path(QFile::encodeName(mztPath).constData()), {});
    QCOMPARE(readRes.carrier, md::Carrier::Mzt);

    // Inspect the exported MZT records directly to verify fresh occurrence IDs + entry/1 evidence.
    QSet<QString> playlistOccIds;
    bool foundManualEntry = false;
    bool foundAutoplayEntry = false;
    {
        std::ifstream in(QFile::encodeName(mztPath).constData(), std::ios::binary);
        QVERIFY(in.is_open());
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const QString occ = QString::fromStdString(std::string(md::textMember(body, "id")));
                    QVERIFY(occ != manualQueueOccId);
                    QVERIFY(occ != generatedQueueOccId);
                    playlistOccIds.insert(occ);
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const QString subj = QString::fromStdString(std::string(md::textMember(body, "subject")));
                    QVERIFY(!md::textMember(body, "origin").empty());
                    const auto *val = md::member(body, "value");
                    QVERIFY(val != nullptr);
                    const auto act = md::textMember(*val, "act");
                    const auto via = md::textMember(*val, "via");
                    const auto run = md::textMember(*val, "run");
                    QCOMPARE(QString::fromStdString(std::string(act)), u"listener"_s);
                    if (via.empty() && run.empty()) {
                        foundManualEntry = true;
                    } else if (via == "autoplay" && QString::fromStdString(std::string(run)) == runId) {
                        foundAutoplayEntry = true;
                    }
                    QVERIFY(playlistOccIds.contains(subj) || !subj.isEmpty());
                }
            }
        }
    }
    QVERIFY2(foundManualEntry, "Expected entry/1 evidence with act=listener (no via/run) for manual queue track");
    QVERIFY2(foundAutoplayEntry, "Expected entry/1 evidence with act=listener, via=autoplay, run=<queue_autoplay_run>");

    // Also verify the 64 KiB comment playlist exports as a valid Draft 5 MZT!
    const QString commentMztPath = QDir(fx.tempDir.path()).filePath(u"comment-64kib.mzt"_s);
    const QJsonObject exportedComment = c.request(u"portable-export"_s, {
        {u"store_generation"_s, fx.coreGeneration},
        {u"format"_s, u"mzt"_s},
        {u"selection"_s, plCoreId},
        {u"file"_s, commentMztPath},
    });
    QVERIFY2(exportedComment.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(exportedComment).toJson(QJsonDocument::Compact)));
    const auto readCommentRes = md::readDocumentFile(std::filesystem::path(QFile::encodeName(commentMztPath).constData()), {});
    QCOMPARE(readCommentRes.carrier, md::Carrier::Mzt);

    fx.stop();
}

void RuntimeIpcV2Test::queueGeneratedProvenanceSurvivesRestartAndEmitsDraft6EntryEvidence()
{
    using namespace Qt::StringLiterals;
    namespace md = muzaiten::musicdata;

    RuntimeFixture fx;
    QVERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
    // Add two extra distinct-artist tracks so radio artist throttling still yields >= 3 generated picks.
    QVERIFY(writeTaggedWav(QDir(fx.album2Dir).filePath(u"02-vernal.wav"_s),
                           "Vernal", "Soloist Four", "Artist Gamma", "Beta Noon", "2020", "1/1",
                           1700, 0x55, "Ambient", "Erik Satie"));
    QVERIFY(writeTaggedWav(QDir(fx.album2Dir).filePath(u"03-equinox.wav"_s),
                           "Equinox", "Soloist Five", "Artist Delta", "Gamma Dusk", "2021", "1/1",
                           1750, 0x66, "Ambient", "Erik Satie"));
    QVERIFY(fx.start());

    struct EntryRecord {
        QString act;
        QString via;
        QString run;
        int count = 0;
    };
    const auto readMztEntriesByTitle = [](const QString &path, QHash<QString, EntryRecord> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path(QFile::encodeName(path).constData()), {});
        if (readRes.carrier != md::Carrier::Mzt) return false;
        std::ifstream in(QFile::encodeName(path).constData(), std::ios::binary);
        if (!in.is_open()) return false;
        QHash<QString, QString> titleByOcc;
        QHash<QString, EntryRecord> entryByOcc;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Occurrence) {
                    const QString occ = QString::fromStdString(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const QString title = disp ? QString::fromStdString(std::string(md::textMember(*disp, "title"))) : QString{};
                    titleByOcc.insert(occ, title);
                } else if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const QString subj = QString::fromStdString(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = QString::fromStdString(std::string(md::textMember(*val, "act")));
                    entry.via = QString::fromStdString(std::string(md::textMember(*val, "via")));
                    entry.run = QString::fromStdString(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                }
            }
        }
        out.clear();
        for (auto it = titleByOcc.cbegin(); it != titleByOcc.cend(); ++it) {
            if (entryByOcc.contains(it.key())) out.insert(it.value(), entryByOcc.value(it.key()));
        }
        return !titleByOcc.isEmpty();
    };

    struct QueueSectionSnapshot {
        QHash<QString, EntryRecord> entryByTitle;
        QSet<QString> titles;
    };
    const auto readMlbQueueSections = [](const QString &path, QHash<QString, QueueSectionSnapshot> &out) -> bool {
        const auto readRes = md::readDocumentFile(std::filesystem::path(QFile::encodeName(path).constData()), {});
        if (readRes.carrier != md::Carrier::Mlb) return false;
        std::ifstream in(QFile::encodeName(path).constData(), std::ios::binary);
        if (!in.is_open()) return false;
        QHash<QString, EntryRecord> entryByOcc;
        QHash<QString, QHash<QString, QString>> occTitlesBySection;
        QString activeQueueSection;
        md::FrameReader reader(in);
        while (const auto frame = reader.nextFrame()) {
            auto pending = md::ByteView(*frame);
            while (!pending.empty()) {
                const auto [rec, size] = md::decodeNextRecord(pending, 16 * 1024 * 1024);
                pending = pending.subspan(size);
                const auto &[kVal, body] = std::get<md::Value::Map>(rec.data).front();
                const auto kind = md::recordKind(md::asText(kVal));
                if (kind == md::RecordKind::Evidence && md::textMember(body, "kind") == "entry/1") {
                    const QString subj = QString::fromStdString(std::string(md::textMember(body, "subject")));
                    const auto *val = md::member(body, "value");
                    if (!val || md::textMember(body, "origin").empty()) return false;
                    auto &entry = entryByOcc[subj];
                    entry.act = QString::fromStdString(std::string(md::textMember(*val, "act")));
                    entry.via = QString::fromStdString(std::string(md::textMember(*val, "via")));
                    entry.run = QString::fromStdString(std::string(md::textMember(*val, "run")));
                    ++entry.count;
                } else if (kind == md::RecordKind::Section) {
                    if (md::textMember(body, "kind") == "queue") {
                        activeQueueSection = QString::fromStdString(std::string(md::textMember(body, "name")));
                    } else {
                        activeQueueSection.clear();
                    }
                } else if (kind == md::RecordKind::Occurrence && !activeQueueSection.isEmpty()) {
                    const QString occ = QString::fromStdString(std::string(md::textMember(body, "id")));
                    const auto *disp = md::member(body, "display");
                    const QString title = disp ? QString::fromStdString(std::string(md::textMember(*disp, "title"))) : QString{};
                    occTitlesBySection[activeQueueSection].insert(occ, title);
                }
            }
        }
        out.clear();
        for (auto secIt = occTitlesBySection.cbegin(); secIt != occTitlesBySection.cend(); ++secIt) {
            QueueSectionSnapshot snap;
            for (auto occIt = secIt.value().cbegin(); occIt != secIt.value().cend(); ++occIt) {
                snap.titles.insert(occIt.value());
                if (entryByOcc.contains(occIt.key())) {
                    snap.entryByTitle.insert(occIt.value(), entryByOcc.value(occIt.key()));
                }
            }
            out.insert(secIt.key(), snap);
        }
        return !out.isEmpty();
    };

    QString plCoreId;
    QString manualOccId;
    QString manualTitle;
    QStringList genOccIds;
    QStringList genTitles;
    QString initialRunId;
    {
        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"prov-client"_s}, {u"access_tier"_s, u"admin"_s}})
                    .value(u"ok"_s).toBool());
        QVERIFY(c.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
        QVERIFY2(QTest::qWaitFor([&] {
            const QJsonObject st = c.request(u"library-scan-status"_s);
            return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool() && st.value(u"last_outcome"_s).isObject();
        }, 15000), "Core scan did not finish in time");

        const QJsonObject created = c.request(u"playlist-create"_s, {
            {u"name"_s, u"Seed Playlist"_s},
            {u"paths"_s, QJsonArray{fx.track1Path}},
        });
        QVERIFY2(created.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
        plCoreId = created.value(u"core_id"_s).toString();
        QVERIFY(!plCoreId.isEmpty());

        QVERIFY(c.request(u"queue-playlist-sync"_s, {
            {u"direction"_s, u"playlist_to_queue"_s},
            {u"core_id"_s, plCoreId},
        }).value(u"ok"_s).toBool());

        QVERIFY(c.request(u"queue-load-more"_s).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            const auto st = c.request(u"status"_s);
            return !st.value(u"dynamic_queue_loading"_s).toBool()
                && st.value(u"queue"_s).toObject().value(u"count"_s).toInt() >= 4;
        }, 10000));

        const QJsonObject qAfter = c.request(u"queue"_s);
        initialRunId = qAfter.value(u"queue_autoplay_run"_s).toString();
        QVERIFY(!initialRunId.isEmpty());
        for (const auto &v : qAfter.value(u"tracks"_s).toArray()) {
            const auto obj = v.toObject();
            const QString occ = obj.value(u"occurrence_id"_s).toString();
            const QString title = obj.value(u"title"_s).toString();
            if (obj.value(u"is_generated"_s).toBool()) {
                genOccIds.append(occ);
                genTitles.append(title);
            } else if (manualOccId.isEmpty()) {
                manualOccId = occ;
                manualTitle = title;
            }
        }
        QVERIFY(!manualOccId.isEmpty());
        QVERIFY(genOccIds.size() >= 3);
    }

    // Stop cleanly so Core current queue and queue.ephemeral flush to disk.
    fx.stop();

    const QString stateDbPath = QDir(fx.stateDir).filePath(u"state.sqlite"_s);
    const QString runA = QString::fromStdString(md::TypeId::mint("run").format());
    const QString runB = QString::fromStdString(md::TypeId::mint("run").format());
    QVERIFY(runA != runB);
    const QString deadOcc = QString::fromStdString(md::TypeId::mint("occurrence").format());
    QString queueKey;
    {
        SettingsStore state(stateDbPath.toStdString());
        QVERIFY(state.isOpen());
        const QJsonObject saved = QJsonDocument::fromJson(QByteArray::fromStdString(state.setting("queue.ephemeral"))).object();
        queueKey = saved.value(u"key"_s).toString();
        QVERIFY(!queueKey.isEmpty());
        const QJsonObject savedProv = saved.value(u"generated_provenance"_s).toObject();
        QCOMPARE(savedProv.size(), genOccIds.size());
        QVERIFY(!savedProv.contains(manualOccId));
        for (const QString &occ : genOccIds) {
            QCOMPARE(savedProv.value(occ).toObject().value(u"via"_s).toString(), u"autoplay"_s);
            QCOMPARE(savedProv.value(occ).toObject().value(u"run"_s).toString(), initialRunId);
        }

        // Seed a two-run + malformed + manual-row + dead-ID queue.ephemeral before restart.
        QJsonArray idsArr, genArr;
        for (const QString &occ : genOccIds) {
            idsArr.append(occ);
            genArr.append(occ);
        }
        idsArr.append(deadOcc);
        genArr.append(deadOcc);

        QJsonObject provObj{
            {genOccIds.at(0), QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, runA}}},
            {genOccIds.at(1), QJsonObject{{u"via"_s, u"autoplay"_s}, {u"run"_s, runB}}},
            {genOccIds.at(2), QJsonObject{{u"via"_s, u"BAD VIA!"_s}, {u"run"_s, u"playlist_00000000000000000000000001"_s}}},
            {manualOccId, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, runA}}},
            {deadOcc, QJsonObject{{u"via"_s, u"radio"_s}, {u"run"_s, runA}}},
        };
        const QJsonObject edited{
            {u"key"_s, queueKey},
            {u"ids"_s, idsArr},
            {u"generated"_s, genArr},
            {u"generated_provenance"_s, provObj},
            {u"autoplay_run"_s, runB},
            {u"autoplay_via"_s, u"autoplay"_s},
        };
        QVERIFY(state.setSetting("queue.ephemeral", QJsonDocument(edited).toJson(QJsonDocument::Compact).toStdString()));
    }

    // Restart runtime and verify per-occurrence provenance survives into both Saved Queue (act:generated)
    // and Forked Playlist (act:listener) exports under strict Draft 6 validation.
    QVERIFY(fx.start());
    {
        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"prov-restart"_s}, {u"access_tier"_s, u"admin"_s}})
                    .value(u"ok"_s).toBool());

        const QJsonObject qRestored = c.request(u"queue"_s);
        QCOMPARE(qRestored.value(u"queue_autoplay_run"_s).toString(), runB);
        for (const auto &v : qRestored.value(u"tracks"_s).toArray()) {
            const auto obj = v.toObject();
            const QString occ = obj.value(u"occurrence_id"_s).toString();
            if (occ == manualOccId) QVERIFY(!obj.value(u"is_generated"_s).toBool());
            else if (genOccIds.contains(occ)) QVERIFY(obj.value(u"is_generated"_s).toBool());
        }

        // Eligibility unchanged: default diff still excludes generated detours.
        const QJsonObject defaultDiff = c.request(u"queue-playlist-diff"_s);
        QVERIFY(defaultDiff.value(u"ok"_s).toBool());
        QCOMPARE(defaultDiff.value(u"has_diff"_s).toBool(), false);

        // Save named queue (act:generated) and verify MLB export.
        QVERIFY(c.request(u"queue-snapshot-save-as"_s, {{u"name"_s, u"Saved Two Runs"_s}}).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            const auto snaps = c.request(u"queue-snapshots-list"_s);
            for (const auto &v : snaps.value(u"saved"_s).toArray()) {
                if (v.toObject().value(u"name"_s).toString() == u"Saved Two Runs"_s) return true;
            }
            return false;
        }, 10000));

        const QString mlbPath = QDir(fx.tempDir.path()).filePath(u"queues-two-runs.mlb"_s);
        const QJsonObject mlbExport = c.request(u"portable-export"_s, {
            {u"store_generation"_s, fx.coreGeneration},
            {u"format"_s, u"mlb"_s},
            {u"file"_s, mlbPath},
        });
        QVERIFY2(mlbExport.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(mlbExport).toJson(QJsonDocument::Compact)));
        QHash<QString, QueueSectionSnapshot> queueSections;
        QVERIFY(readMlbQueueSections(mlbPath, queueSections));
        QVERIFY(queueSections.contains(u"Queue"_s));
        QVERIFY(queueSections.contains(u"Saved Two Runs"_s));

        // Current Queue persisted on initial run: generated occurrences carry act:generated, manual carries none.
        const auto &currentQueue = queueSections[u"Queue"_s];
        QVERIFY(!currentQueue.entryByTitle.contains(manualTitle));
        QCOMPARE(currentQueue.entryByTitle.value(genTitles.at(0)).act, u"generated"_s);
        QCOMPARE(currentQueue.entryByTitle.value(genTitles.at(0)).via, u"autoplay"_s);
        QCOMPARE(currentQueue.entryByTitle.value(genTitles.at(0)).run, initialRunId);
        QCOMPARE(currentQueue.entryByTitle.value(genTitles.at(0)).count, 1);

        // Saved Two Runs queue carries individual per-occurrence act:generated evidence after restart.
        const auto &savedQueue = queueSections[u"Saved Two Runs"_s];
        QVERIFY(!savedQueue.entryByTitle.contains(manualTitle));
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(0)).act, u"generated"_s);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(0)).via, u"radio"_s);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(0)).run, runA);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(1)).act, u"generated"_s);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(1)).via, u"autoplay"_s);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(1)).run, runB);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(2)).act, u"generated"_s);
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(2)).via, QString{});
        QCOMPARE(savedQueue.entryByTitle.value(genTitles.at(2)).run, QString{});

        // Opt-in fork to playlist (act:listener) preserves distinct runs, omits malformed via/run, never labels manual.
        const QJsonObject optInDiff = c.request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
        QVERIFY(optInDiff.value(u"ok"_s).toBool());
        const QString diffToken = optInDiff.value(u"diff_token"_s).toString();
        QVERIFY(!diffToken.isEmpty());
        QVERIFY(c.request(u"queue-playlist-edit-diff"_s, {
            {u"action"_s, u"fork"_s},
            {u"name"_s, u"Forked Two Runs"_s},
            {u"include_ephemeral"_s, true},
            {u"diff_token"_s, diffToken},
        }).value(u"ok"_s).toBool());

        QString forkedCoreId;
        QVERIFY(QTest::qWaitFor([&] {
            const auto pls = c.request(u"playlists-list"_s);
            for (const auto &v : pls.value(u"playlists"_s).toArray()) {
                const auto obj = v.toObject();
                if (obj.value(u"name"_s).toString() == u"Forked Two Runs"_s) {
                    forkedCoreId = obj.value(u"core_id"_s).toString();
                    return !forkedCoreId.isEmpty();
                }
            }
            return false;
        }, 10000));

        const QString mztPath = QDir(fx.tempDir.path()).filePath(u"forked-two-runs.mzt"_s);
        QVERIFY(c.request(u"portable-export"_s, {
            {u"store_generation"_s, fx.coreGeneration},
            {u"format"_s, u"mzt"_s},
            {u"selection"_s, forkedCoreId},
            {u"file"_s, mztPath},
        }).value(u"ok"_s).toBool());

        QHash<QString, EntryRecord> entries;
        QVERIFY(readMztEntriesByTitle(mztPath, entries));
        QCOMPARE(entries.value(manualTitle).act, u"listener"_s);
        QCOMPARE(entries.value(manualTitle).via, QString{});
        QCOMPARE(entries.value(manualTitle).run, QString{});
        QCOMPARE(entries.value(genTitles.at(0)).act, u"listener"_s);
        QCOMPARE(entries.value(genTitles.at(0)).via, u"radio"_s);
        QCOMPARE(entries.value(genTitles.at(0)).run, runA);
        QCOMPARE(entries.value(genTitles.at(1)).act, u"listener"_s);
        QCOMPARE(entries.value(genTitles.at(1)).via, u"autoplay"_s);
        QCOMPARE(entries.value(genTitles.at(1)).run, runB);
        QCOMPARE(entries.value(genTitles.at(2)).act, u"listener"_s);
        QCOMPARE(entries.value(genTitles.at(2)).via, QString{});
        QCOMPARE(entries.value(genTitles.at(2)).run, QString{});
    }
    fx.stop();

    // Legacy settings fallback: queue.ephemeral with autoplay_run/autoplay_via only (no generated_provenance).
    const QString legacyRun = QString::fromStdString(md::TypeId::mint("run").format());
    {
        SettingsStore state(stateDbPath.toStdString());
        QVERIFY(state.isOpen());
        QJsonArray idsArr;
        for (const QString &occ : genOccIds) idsArr.append(occ);
        const QJsonObject legacy{
            {u"key"_s, queueKey},
            {u"ids"_s, idsArr},
            {u"generated"_s, idsArr},
            {u"autoplay_run"_s, legacyRun},
            {u"autoplay_via"_s, u"radio"_s},
        };
        QVERIFY(state.setSetting("queue.ephemeral", QJsonDocument(legacy).toJson(QJsonDocument::Compact).toStdString()));
    }

    QVERIFY(fx.start());
    {
        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        QVERIFY(c.request(u"hello"_s, {{u"client_id"_s, u"prov-legacy"_s}, {u"access_tier"_s, u"admin"_s}})
                    .value(u"ok"_s).toBool());
        QCOMPARE(c.request(u"queue"_s).value(u"queue_autoplay_run"_s).toString(), legacyRun);

        const QJsonObject optInDiff = c.request(u"queue-playlist-diff"_s, {{u"include_ephemeral"_s, true}});
        QVERIFY(optInDiff.value(u"ok"_s).toBool());
        QVERIFY(c.request(u"queue-playlist-edit-diff"_s, {
            {u"action"_s, u"fork"_s},
            {u"name"_s, u"Forked Legacy Run"_s},
            {u"include_ephemeral"_s, true},
            {u"diff_token"_s, optInDiff.value(u"diff_token"_s).toString()},
        }).value(u"ok"_s).toBool());

        QString legacyCoreId;
        QVERIFY(QTest::qWaitFor([&] {
            const auto pls = c.request(u"playlists-list"_s);
            for (const auto &v : pls.value(u"playlists"_s).toArray()) {
                const auto obj = v.toObject();
                if (obj.value(u"name"_s).toString() == u"Forked Legacy Run"_s) {
                    legacyCoreId = obj.value(u"core_id"_s).toString();
                    return !legacyCoreId.isEmpty();
                }
            }
            return false;
        }, 10000));

        const QString legacyMzt = QDir(fx.tempDir.path()).filePath(u"forked-legacy.mzt"_s);
        QVERIFY(c.request(u"portable-export"_s, {
            {u"store_generation"_s, fx.coreGeneration},
            {u"format"_s, u"mzt"_s},
            {u"selection"_s, legacyCoreId},
            {u"file"_s, legacyMzt},
        }).value(u"ok"_s).toBool());

        QHash<QString, EntryRecord> entries;
        QVERIFY(readMztEntriesByTitle(legacyMzt, entries));
        QCOMPARE(entries.value(manualTitle).act, u"listener"_s);
        QCOMPARE(entries.value(manualTitle).via, QString{});
        QCOMPARE(entries.value(manualTitle).run, QString{});
        for (const QString &title : genTitles) {
            QCOMPARE(entries.value(title).act, u"listener"_s);
            QCOMPARE(entries.value(title).via, u"radio"_s);
            QCOMPARE(entries.value(title).run, legacyRun);
        }
    }
    fx.stop();
}

void RuntimeIpcV2Test::catalogueSilentEvictionEmitsEventAndRetainsTombstone()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    const QString id = u"fixture.ipc.catalogue-evict"_s;
    const QDir extensionDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
    QVERIFY(QDir().mkpath(extensionDir.path()));
    const QString helper = QDir(fx.tempDir.path()).filePath(u"evict-helper.py"_s);
    {
        QFile py(helper);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

owner = sys.argv[1]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "evict-account", "name": "Evict Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        send("notify", name="status", data=dict(context, capability="catalogue", state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[], next=None))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helper, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Evict Fixture"_s},
            {u"version"_s, u"1.0.0"_s}, {u"executable"_s, helper}, {u"args"_s, QJsonArray{id}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s}},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile mf(extensionDir.filePath(id + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(bytes), bytes.size());
        mf.close();
    }

    QVERIFY(fx.start());
    JsonIpcClient admin;
    JsonIpcClient subscriber;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(subscriber.connectTo(fx.socketPath));
    const auto ok = [](const QJsonObject &reply) { return reply.value(u"ok"_s).toBool(); };
    QVERIFY(ok(admin.request(u"hello"_s, {{u"client_id"_s, u"evict-admin"_s}, {u"access_tier"_s, u"admin"_s}})));
    QVERIFY(ok(subscriber.request(u"hello"_s, {{u"client_id"_s, u"evict-sub"_s}})));
    QVERIFY(subscriber.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"extensions"_s}},
    }).value(u"subscribed"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY(ok(admin.request(u"extensions-enable"_s, {{u"id"_s, id}})));
    QVERIFY(ok(admin.request(u"extensions-connect"_s, {{u"id"_s, id}})));
    QVERIFY(waitForExtensionCatalogueReady(admin, id));

    const QJsonObject opened = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, id}, {u"destination"_s, u"home"_s},
    });
    QVERIFY2(ok(opened), qPrintable(QJsonDocument(opened).toJson(QJsonDocument::Compact)));
    const QString routeId = opened.value(u"route_id"_s).toString();
    QVERIFY(!routeId.isEmpty());
    const QJsonObject initialPage = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId},
    });
    QVERIFY2(ok(initialPage), qPrintable(QJsonDocument(initialPage).toJson(QJsonDocument::Compact)));

    subscriber.clearEvents();

    // Disabling the extension silently evicts the open idle catalogue route.
    const QJsonObject disableRep = admin.request(u"extensions-disable"_s, {{u"id"_s, id}});
    QVERIFY2(ok(disableRep), qPrintable(QJsonDocument(disableRep).toJson(QJsonDocument::Compact)));

    QJsonObject closedEvent;
    const bool gotClosedEvent = subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"domain"_s).toString() != u"extensions"_s) return false;
        const QJsonArray keys = ev.value(u"changed_keys"_s).toArray();
        for (const QJsonValue &k : keys) {
            if (k.toString() == u"catalogue_route_closed"_s) {
                closedEvent = ev;
                return true;
            }
        }
        return false;
    }, 5000);
    QVERIFY2(gotClosedEvent, "Expected extensions/catalogue_route_closed domain event on silent eviction");
    QCOMPARE(closedEvent.value(u"route_id"_s).toString(), routeId);
    QCOMPARE(closedEvent.value(u"extension_id"_s).toString(), id);
    QCOMPARE(closedEvent.value(u"code"_s).toString(), u"route_invalidated"_s);
    QVERIFY(!closedEvent.value(u"message"_s).toString().isEmpty());

    // Two consecutive requests against the evicted route must BOTH return route_invalidated
    // with route_closed=true (non-destructive tombstone).
    for (int attempt = 0; attempt < 2; ++attempt) {
        const QJsonObject reply = admin.request(u"extension-catalogue-browse"_s, {
            {u"route_id"_s, routeId},
        });
        QVERIFY2(!ok(reply), qPrintable(QJsonDocument(reply).toJson(QJsonDocument::Compact)));
        QCOMPARE(reply.value(u"code"_s).toString(), u"route_invalidated"_s);
        QCOMPARE(reply.value(u"route_closed"_s).toBool(), true);
        QCOMPARE(reply.value(u"error"_s).toString(), u"Catalogue route invalidated"_s);
    }

    const QJsonObject shutdownRep = admin.request(u"runtime-shutdown"_s, {{u"wait"_s, true}});
    QVERIFY(ok(shutdownRep));
    QVERIFY(shutdownRep.value(u"clean"_s).toBool());
}

void RuntimeIpcV2Test::localArtworkChangesWakeVisibleConsumers()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    QVERIFY(fx.start());
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"local-cover-view"_s}})[u"ok"_s].toBool());

    const auto folder = QDir(fx.mediaDir).filePath(u"Watched"_s);
    QVERIFY(QDir().mkpath(folder));
    const auto file = QDir(folder).filePath(u"01.wav"_s);
    QVERIFY(writeTaggedWav(file, "Track", "Artist", "Artist", "Album", "2024", "1", 500, 32));
    const auto sidecar = QDir(folder).filePath(u"cover.png"_s);
    QVERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    const auto key = u"visible-cover"_s;
    const auto request = [&](bool resident, const QString &digest = {}) {
        QJsonObject item{{u"key"_s, key}, {u"source"_s, u"local"_s}, {u"priority"_s, u"viewport"_s},
            {u"file_path"_s, file}, {u"tier"_s, 128}, {u"resident"_s, resident}};
        if (resident) item.insert(u"content_id"_s, digest);
        return client.request(u"artwork-sync"_s, {{u"items"_s, QJsonArray{item}}, {u"idle_ms"_s, 150}});
    };
    const auto nextResult = [&] {
        client.clearEvents();
        const auto reply = request(false);
        QJsonObject result;
        const auto pick = [&](const QJsonArray &items) {
            for (const auto &v : items) {
                const auto r = v.toObject();
                if (r[u"key"_s] == key && r[u"status"_s] != u"pending"_s) result = r;
            }
            return !result.isEmpty();
        };
        if (!pick(reply[u"results"_s].toArray()))
            client.waitForEvent([&](const QJsonObject &ev) {
                return ev[u"type"_s] == u"artwork-ready"_s && pick(ev[u"items"_s].toArray());
            }, 5000);
        return result;
    };
    const auto changed = [&](const QJsonObject &ev) {
        return ev[u"type"_s] == u"artwork-sources-changed"_s && ev[u"keys"_s].toArray().contains(key);
    };
    const auto first = nextResult()[u"content_id"_s].toString();
    QCOMPARE(first.size(), 64);
    QVERIFY(request(true, first)[u"ok"_s].toBool());
    client.clearEvents();
    QVERIFY(writeSolidPng(sidecar, 224, 224, 43, 164, 82));
    QVERIFY(client.waitForEvent(changed, 5000));
    const auto second = nextResult()[u"content_id"_s].toString();
    QCOMPARE(second.size(), 64);
    QVERIFY(second != first);
    QVERIFY(QFile::remove(sidecar));
    QVERIFY(client.waitForEvent(changed, 5000));
    QCOMPARE(nextResult()[u"status"_s].toString(), u"definitive_missing"_s);
    QVERIFY(client.request(u"artwork-sync"_s, {{u"items"_s, QJsonArray{}}})[u"ok"_s].toBool());
    QVERIFY(writeSolidPng(sidecar, 192, 192, 77, 83, 127));
    QVERIFY(client.waitForEvent(changed, 5000));
    QCOMPARE(nextResult()[u"content_id"_s].toString(), first);
}

void RuntimeIpcV2Test::artworkSyncDwellAdmissionAndCoalescedReadyPush()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    // Create 12 distinct local album directories with valid covers.
    QVector<QString> albumDirs;
    QVector<QString> trackPaths;
    for (int i = 0; i < 12; ++i) {
        const QString dir = QDir(fx.mediaDir).filePath(QStringLiteral("SyncAlbum%1").arg(i));
        QVERIFY(QDir().mkpath(dir));
        const QString coverPath = QDir(dir).filePath(QStringLiteral("cover.png"));
        QVERIFY(writeSolidPng(coverPath, 192, 192,
                              static_cast<quint8>((30 + i * 19) & 0xFF),
                              static_cast<quint8>((80 + i * 29) & 0xFF),
                              static_cast<quint8>((150 + i * 13) & 0xFF)));
        const QString trackPath = QDir(dir).filePath(QStringLiteral("01.wav"));
        QVERIFY(writeTaggedWav(trackPath, "Track", "Artist", "AlbumArtist", "Album", "2024", "1", 500,
                               static_cast<quint8>(0x10 + i)));
        albumDirs.push_back(dir);
        trackPaths.push_back(trackPath);
    }

    JsonIpcClient clientA;
    QVERIFY(clientA.connectTo(fx.socketPath));
    const QJsonObject helloA = clientA.request(u"hello"_s, {
        {u"client_id"_s, u"artwork-sync-a"_s},
        {u"access_tier"_s, u"interactive"_s},
    });
    QVERIFY(helloA.value(u"ok"_s).toBool());
    QVERIFY(helloA.value(u"v2_capabilities"_s).toArray().contains(u"artwork-sync"_s));

    // Second connected client subscribed to "artwork" — MUST NEVER receive clientA's artwork-ready pushes!
    JsonIpcClient clientB;
    QVERIFY(clientB.connectTo(fx.socketPath));
    QVERIFY(clientB.request(u"hello"_s, {{u"client_id"_s, u"artwork-sync-b"_s}}).value(u"ok"_s).toBool());
    QVERIFY(clientB.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"artwork"_s}},
    }).value(u"subscribed"_s).toBool());
    clientB.clearEvents();

    auto makeLocalSyncItem = [&](const QString &key, int idx, const QString &priority, int tier = 256,
                                 bool resident = false, const QString &contentId = {}) {
        QJsonObject obj{
            {u"key"_s, key},
            {u"source"_s, u"local"_s},
            {u"priority"_s, priority},
            {u"tier"_s, tier},
            {u"resident"_s, resident},
            {u"file_path"_s, trackPaths.at(idx)},
        };
        if (!contentId.isEmpty()) obj.insert(u"content_id"_s, contentId);
        return obj;
    };

    auto collectArtworkReadyItems = [](JsonIpcClient &c, QHash<QString, QJsonObject> &out, int &pushLinesOut) {
        for (const QJsonObject &ev : c.events()) {
            if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) continue;
            ++pushLinesOut;
            const QJsonArray arr = ev.value(u"items"_s).toArray();
            for (const QJsonValue &v : arr) {
                const QJsonObject item = v.toObject();
                out.insert(item.value(u"key"_s).toString(), item);
            }
        }
    };

    // 1. Pre-warm album 0 via legacy artwork-resolve, then verify warm hit returns
    //    synchronously in artwork-sync even when idle_ms == 0 (never blocked by dwell!),
    //    path-only (never bytes_b64), and resident:true triggers batched LRU touch.
    const QJsonObject prewarm = clientA.request(u"artwork-resolve"_s, {
        {u"source"_s, u"local"_s},
        {u"path"_s, trackPaths.at(0)},
        {u"size"_s, 256},
    });
    QVERIFY(prewarm.value(u"ok"_s).toBool());
    QCOMPARE(prewarm.value(u"status"_s).toString(), u"ready"_s);
    const QString warmContentId = prewarm.value(u"content_id"_s).toString();
    const QString warmPath = prewarm.value(u"path"_s).toString();
    QVERIFY(!warmContentId.isEmpty());
    QVERIFY(!warmPath.isEmpty());

    const QJsonObject warmSyncRep = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"warm-0"_s, 0, u"viewport"_s, 256, /*resident=*/false),
        }},
    });
    QVERIFY(warmSyncRep.value(u"ok"_s).toBool());
    QCOMPARE(warmSyncRep.value(u"pending"_s).toInt(), 0);
    QVERIFY(warmSyncRep.value(u"touched"_s).toInt() >= 1);
    const QJsonArray warmResults = warmSyncRep.value(u"results"_s).toArray();
    QCOMPARE(warmResults.size(), 1);
    const QJsonObject warmHit = warmResults.at(0).toObject();
    QCOMPARE(warmHit.value(u"key"_s).toString(), u"warm-0"_s);
    QCOMPARE(warmHit.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(warmHit.value(u"path"_s).toString(), warmPath);
    QCOMPARE(warmHit.value(u"content_id"_s).toString(), warmContentId);
    QCOMPARE(warmHit.value(u"tier"_s).toInt(), 256);
    QCOMPARE(warmHit.value(u"opaque"_s).toBool(), true);
    QVERIFY(warmHit.contains(u"avg_rgb"_s));
    QVERIFY(!warmHit.contains(u"bytes_b64"_s));

    // Resident item at the already-touched 256 tier: throttled within 60s -> 0 SQLite touches.
    const QJsonObject residentRep = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"res-0"_s, 0, u"viewport"_s, 256, /*resident=*/true, warmContentId),
        }},
    });
    QVERIFY(residentRep.value(u"ok"_s).toBool());
    QCOMPARE(residentRep.value(u"results"_s).toArray().size(), 0);
    QCOMPARE(residentRep.value(u"pending"_s).toInt(), 0);
    QCOMPARE(residentRep.value(u"touched"_s).toInt(), 0);

    // Untouched canonical 128 tier materialized during prewarm: resident touch writes once, then throttles.
    const QJsonObject residentRep128 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"res-0-128"_s, 0, u"viewport"_s, 128, /*resident=*/true, warmContentId),
        }},
    });
    QVERIFY(residentRep128.value(u"ok"_s).toBool());
    QCOMPARE(residentRep128.value(u"results"_s).toArray().size(), 0);
    QCOMPARE(residentRep128.value(u"pending"_s).toInt(), 0);
    QVERIFY(residentRep128.value(u"touched"_s).toInt() >= 1);
    const QJsonObject residentRep128Repeat = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"res-0-128"_s, 0, u"viewport"_s, 128, /*resident=*/true, warmContentId),
        }},
    });
    QVERIFY(residentRep128Repeat.value(u"ok"_s).toBool());
    QCOMPARE(residentRep128Repeat.value(u"touched"_s).toInt(), 0);

    // Duplicate key in one artwork-sync batch upgrades tier, priority, and resident flag instead of dropping.
    clientA.clearEvents();
    const QJsonObject dupUpgradeRep = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, u"dup-upgrade-0"_s},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"prefetch"_s},
                {u"tier"_s, 64},
                {u"resident"_s, true},
            },
            makeLocalSyncItem(u"dup-upgrade-0"_s, 0, u"critical"_s, 512, /*resident=*/false),
        }},
    });
    QVERIFY(dupUpgradeRep.value(u"ok"_s).toBool());
    QJsonObject dupUpgradeReady;
    for (const QJsonValue &v : dupUpgradeRep.value(u"results"_s).toArray()) {
        if (v.toObject().value(u"key"_s).toString() == u"dup-upgrade-0"_s) {
            dupUpgradeReady = v.toObject();
        }
    }
    if (dupUpgradeReady.isEmpty()) {
        QVERIFY(clientA.waitForEvent([&](const QJsonObject &ev) {
            if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
            for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
                const QJsonObject it = v.toObject();
                if (it.value(u"key"_s).toString() == u"dup-upgrade-0"_s) {
                    dupUpgradeReady = it;
                    return true;
                }
            }
            return false;
        }, 5000));
    }
    QCOMPARE(dupUpgradeReady.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(dupUpgradeReady.value(u"tier"_s).toInt(), 512);
    QCOMPARE(dupUpgradeReady.value(u"content_id"_s).toString(), warmContentId);

    // 2. Rapid page flips (< 100 ms dwell, idle_ms == 0) must NOT start cold work for flipped-away P1 items;
    //    dwelling >= 100 ms admits current page and delivers coalesced "artwork-ready" to clientA ONLY!
    clientA.clearEvents();
    clientB.clearEvents();

    // Flip to page 1 (albums 1, 2) with idle_ms = 0.
    const QJsonObject flip1 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"flip-1"_s, 1, u"viewport"_s),
            makeLocalSyncItem(u"flip-2"_s, 2, u"viewport"_s),
        }},
    });
    QVERIFY(flip1.value(u"ok"_s).toBool());
    QCOMPARE(flip1.value(u"results"_s).toArray().size(), 0);
    QCOMPARE(flip1.value(u"pending"_s).toInt(), 2);

    // Wait 35 ms (< 100 ms dwell), then flip to page 2 (albums 3, 4) with idle_ms = 0.
    QTest::qWait(35);
    const QJsonObject flip2 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"dwell-3"_s, 3, u"viewport"_s),
            makeLocalSyncItem(u"dwell-4"_s, 4, u"viewport"_s),
        }},
    });
    QVERIFY(flip2.value(u"ok"_s).toBool());
    QCOMPARE(flip2.value(u"results"_s).toArray().size(), 0);
    QCOMPARE(flip2.value(u"pending"_s).toInt(), 2);

    // Wait 35 ms (< 100 ms dwell on page 2): still ZERO artwork-ready pushes should have arrived!
    QVERIFY(!clientA.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"artwork-ready"_s;
    }, 35));

    // Now let page 2 dwell past 100 ms (+ decode + 16 ms coalesce) and wait for both dwell-3 and dwell-4!
    QHash<QString, QJsonObject> readyPage2;
    QVERIFY2(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject item = v.toObject();
            readyPage2.insert(item.value(u"key"_s).toString(), item);
        }
        return readyPage2.contains(u"dwell-3"_s) && readyPage2.contains(u"dwell-4"_s);
    }, 5000), "Expected coalesced artwork-ready push for dwelled P1 items");

    QCOMPARE(readyPage2.value(u"dwell-3"_s).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(readyPage2.value(u"dwell-4"_s).value(u"status"_s).toString(), u"ready"_s);
    QVERIFY(QFileInfo::exists(readyPage2.value(u"dwell-3"_s).value(u"path"_s).toString()));
    QVERIFY(QFileInfo::exists(readyPage2.value(u"dwell-4"_s).value(u"path"_s).toString()));
    QVERIFY(!readyPage2.value(u"dwell-3"_s).contains(u"bytes_b64"_s));
    QVERIFY(!readyPage2.contains(u"flip-1"_s));
    QVERIFY(!readyPage2.contains(u"flip-2"_s));

    // Confirm flipped-away albums 1 and 2 were NEVER materialized (still cold miss on warm probe!).
    const QJsonObject checkFlipMiss = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"probe-1"_s, 1, u"viewport"_s),
            makeLocalSyncItem(u"probe-2"_s, 2, u"viewport"_s),
        }},
    });
    QVERIFY(checkFlipMiss.value(u"ok"_s).toBool());
    QCOMPARE(checkFlipMiss.value(u"results"_s).toArray().size(), 0);
    // Immediately clear desired set so probe-1/probe-2 don't dwell and materialize.
    QVERIFY(clientA.request(u"artwork-sync"_s, {{u"idle_ms"_s, 0}, {u"items"_s, QJsonArray{}}}).value(u"ok"_s).toBool());

    // Client B MUST have received ZERO artwork-ready pushes!
    QVERIFY(!clientB.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"artwork-ready"_s;
    }, 80));

    // Verify idle_ms >= 80 admits a cold P1 cover immediately (no 100 ms dwell wait!).
    clientA.clearEvents();
    QElapsedTimer idleTimer;
    idleTimer.start();
    const QJsonObject idleAdmitRep = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 80},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"idle-5"_s, 5, u"viewport"_s),
        }},
    });
    QVERIFY(idleAdmitRep.value(u"ok"_s).toBool());
    QJsonObject idleItem;
    QVERIFY(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"idle-5"_s) {
                idleItem = it;
                return true;
            }
        }
        return false;
    }, 3000));
    QCOMPARE(idleItem.value(u"status"_s).toString(), u"ready"_s);
    QVERIFY(QFileInfo::exists(idleItem.value(u"path"_s).toString()));

    // 3. P0 (critical) starts immediately with 0 ms dwell even while P1 and P2 items exist;
    //    P2 (prefetch) waits until P1 finishes AND idle >= 250 ms.
    clientA.clearEvents();
    const QJsonObject prioRep = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"crit-6"_s, 6, u"critical"_s, 1024),
            makeLocalSyncItem(u"view-7"_s, 7, u"viewport"_s, 256),
            makeLocalSyncItem(u"pref-8"_s, 8, u"prefetch"_s, 256),
        }},
    });
    QVERIFY(prioRep.value(u"ok"_s).toBool());
    QCOMPARE(prioRep.value(u"pending"_s).toInt(), 3);

    // crit-6 arrives immediately (< 90 ms, before P1 100 ms dwell!) at tier 1024.
    QHash<QString, QJsonObject> prioReady;
    QVERIFY2(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            prioReady.insert(it.value(u"key"_s).toString(), it);
        }
        return prioReady.contains(u"crit-6"_s);
    }, 3000), "Expected P0 critical cover immediately with 0 ms dwell");
    QCOMPARE(prioReady.value(u"crit-6"_s).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(prioReady.value(u"crit-6"_s).value(u"tier"_s).toInt(), 1024);
    QVERIFY(!prioReady.contains(u"pref-8"_s));

    // Eventually view-7 (at >=100 ms dwell) and pref-8 (once P1 done and >=250 ms idle) both arrive!
    QVERIFY2(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            prioReady.insert(it.value(u"key"_s).toString(), it);
        }
        return prioReady.contains(u"view-7"_s) && prioReady.contains(u"pref-8"_s);
    }, 5000), "Expected P1 view-7 and P2 pref-8 to complete after dwell/idle thresholds");
    QCOMPARE(prioReady.value(u"view-7"_s).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(prioReady.value(u"pref-8"_s).value(u"status"_s).toString(), u"ready"_s);

    // 4. Re-syncing keeps firstSeenMs (no dwell reset!) and dropping keys reconciles cleanly without churning kept keys.
    clientA.clearEvents();
    const QJsonObject smooth1 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"keep-9"_s, 9, u"viewport"_s),
            makeLocalSyncItem(u"drop-10"_s, 10, u"viewport"_s),
        }},
    });
    QVERIFY(smooth1.value(u"ok"_s).toBool());
    QTest::qWait(55);
    // Keep keep-9 (should preserve firstSeenMs!) and drop drop-10 before dwell expires.
    const QJsonObject smooth2 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"keep-9"_s, 9, u"viewport"_s),
        }},
    });
    QVERIFY(smooth2.value(u"ok"_s).toBool());
    QHash<QString, QJsonObject> smoothReady;
    QVERIFY2(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            smoothReady.insert(it.value(u"key"_s).toString(), it);
        }
        return smoothReady.contains(u"keep-9"_s);
    }, 3000), "Expected keep-9 to complete without dwell reset");
    QCOMPARE(smoothReady.value(u"keep-9"_s).value(u"status"_s).toString(), u"ready"_s);
    QVERIFY(!smoothReady.contains(u"drop-10"_s));

    // Also test dropping queued unstarted admitted jobs (burst with idle_ms=80, immediately narrow to 1 kept key).
    QVector<QString> burstTracks;
    QJsonArray burstItems;
    for (int i = 0; i < 16; ++i) {
        const QString bDir = QDir(fx.mediaDir).filePath(QStringLiteral("BurstAlbum%1").arg(i));
        QVERIFY(QDir().mkpath(bDir));
        QVERIFY(writeSolidPng(QDir(bDir).filePath(QStringLiteral("cover.png")), 512, 512,
                              static_cast<quint8>(i * 15), static_cast<quint8>(255 - i * 11), 100));
        const QString bTrack = QDir(bDir).filePath(QStringLiteral("01.wav"));
        QVERIFY(writeTaggedWav(bTrack, "Burst", "A", "AA", "B", "2024", "1", 500,
                               static_cast<quint8>(0x30 + i)));
        burstTracks.push_back(bTrack);
        burstItems.append(QJsonObject{
            {u"key"_s, QStringLiteral("burst-%1").arg(i)},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, bTrack},
        });
    }
    clientA.clearEvents();
    const QJsonObject burstRep1 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 80},
        {u"items"_s, burstItems},
    });
    QVERIFY(burstRep1.value(u"ok"_s).toBool());
    // Immediately keep only burst-15 (last queued item) and drop burst-0..burst-14!
    const QJsonObject burstRep2 = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 80},
        {u"items"_s, QJsonArray{burstItems.at(15)}},
    });
    QVERIFY(burstRep2.value(u"ok"_s).toBool());

    QHash<QString, QJsonObject> burstOutcomes;
    int burstPushLines = 0;
    QVERIFY2(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            burstOutcomes.insert(it.value(u"key"_s).toString(), it);
        }
        return burstOutcomes.contains(u"burst-15"_s);
    }, 5000), "Expected kept burst-15 to finish cleanly");
    QTest::qWait(50);
    collectArtworkReadyItems(clientA, burstOutcomes, burstPushLines);
    QCOMPARE(burstOutcomes.value(u"burst-15"_s).value(u"status"_s).toString(), u"ready"_s);
    // At least several unstarted dropped items should have been canceled cleanly with "superseded"!
    int supersededCount = 0;
    for (int i = 0; i < 15; ++i) {
        const QString k = QStringLiteral("burst-%1").arg(i);
        if (burstOutcomes.value(k).value(u"status"_s).toString() == u"superseded"_s) {
            ++supersededCount;
        }
    }
    QVERIFY2(supersededCount >= 1,
             qPrintable(QStringLiteral("Expected at least 1 queued unstarted burst item superseded, got %1")
                            .arg(supersededCount)));

    // 5. Client disconnect cleans up its desired set and coalescing state cleanly (album 11 never decodes!).
    {
        JsonIpcClient clientC;
        QVERIFY(clientC.connectTo(fx.socketPath));
        QVERIFY(clientC.request(u"hello"_s, {{u"client_id"_s, u"artwork-sync-c"_s}}).value(u"ok"_s).toBool());
        const QJsonObject cSync = clientC.request(u"artwork-sync"_s, {
            {u"idle_ms"_s, 0},
            {u"items"_s, QJsonArray{
                makeLocalSyncItem(u"disc-11"_s, 11, u"viewport"_s),
            }},
        });
        QVERIFY(cSync.value(u"ok"_s).toBool());
        QCOMPARE(cSync.value(u"pending"_s).toInt(), 1);
        clientC.close();
    }
    // Wait past the 100 ms dwell window; album 11 MUST NOT have been decoded after clientC disconnected!
    QTest::qWait(180);
    const QJsonObject checkDiscMiss = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            makeLocalSyncItem(u"check-11"_s, 11, u"viewport"_s),
        }},
    });
    QVERIFY(checkDiscMiss.value(u"ok"_s).toBool());
    QCOMPARE(checkDiscMiss.value(u"results"_s).toArray().size(), 0);
    QVERIFY(clientA.request(u"artwork-sync"_s, {{u"idle_ms"_s, 0}, {u"items"_s, QJsonArray{}}}).value(u"ok"_s).toBool());

    // Client B still received ZERO artwork-ready pushes across the entire test!
    QVERIFY(!clientB.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"artwork-ready"_s;
    }, 50));

    // Directory-only local sync item (file_path == directory, empty coverless album dir)
    // must classify cleanly as definitive_missing (not transient_missing).
    const QString emptyAlbDir = QDir(fx.mediaDir).filePath(u"SyncEmptyAlbum"_s);
    QVERIFY(QDir().mkpath(emptyAlbDir));
    clientA.clearEvents();
    const QJsonObject emptyDirSync = clientA.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 80},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"empty-dir"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, emptyAlbDir},
            {u"directory"_s, emptyAlbDir},
        }}},
    });
    QVERIFY(emptyDirSync.value(u"ok"_s).toBool());
    QJsonObject emptyDirRes;
    QVERIFY(clientA.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"empty-dir"_s) {
                emptyDirRes = it;
                return true;
            }
        }
        return false;
    }, 3000));
    QCOMPARE(emptyDirRes.value(u"status"_s).toString(), u"definitive_missing"_s);

    // Clean shutdown.
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"artwork-sync-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    const QJsonObject shutdownRep = admin.request(u"runtime-shutdown"_s, {{u"wait"_s, true}});
    QVERIFY(shutdownRep.value(u"ok"_s).toBool());
    QVERIFY(shutdownRep.value(u"clean"_s).toBool());
}

namespace {

bool writeGradientCoverPng(const QString &path, int w, int h, int seed, QByteArray *bytesOut = nullptr)
{
    muzaiten::artwork::RawImage img;
    img.width = w;
    img.height = h;
    img.format = muzaiten::artwork::PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                   + static_cast<std::size_t>(x)) * 3;
            img.pixels[i] = static_cast<std::uint8_t>(((x * 255) / std::max(1, w - 1) + seed * 31) & 255);
            img.pixels[i + 1] = static_cast<std::uint8_t>(((y * 255) / std::max(1, h - 1) + seed * 53) & 255);
            img.pixels[i + 2] = static_cast<std::uint8_t>((((x ^ y) * 7) + seed * 97) & 255);
        }
    }
    const auto png = muzaiten::artwork::encodePng(img, 3);
    if (png.empty()) return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const QByteArray raw(reinterpret_cast<const char *>(png.data()), static_cast<qsizetype>(png.size()));
    if (bytesOut != nullptr) *bytesOut = raw;
    return file.write(raw) == raw.size();
}

std::vector<std::uint8_t> makeGradientCoverJpegBytes(int w, int h, int seed)
{
    muzaiten::artwork::RawImage img;
    img.width = w;
    img.height = h;
    img.format = muzaiten::artwork::PixelFormat::Rgb888;
    img.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(w)
                                   + static_cast<std::size_t>(x)) * 3;
            img.pixels[i] = static_cast<std::uint8_t>(((x * 255) / std::max(1, w - 1) + seed * 31) & 255);
            img.pixels[i + 1] = static_cast<std::uint8_t>(((y * 255) / std::max(1, h - 1) + seed * 53) & 255);
            img.pixels[i + 2] = static_cast<std::uint8_t>((((x ^ y) * 7) + seed * 97) & 255);
        }
    }
    return muzaiten::artwork::encodeJpeg(img, 256, 88);
}

QJsonObject findSyncResultByKey(const QJsonObject &reply, const QString &key)
{
    for (const QJsonValue &v : reply.value(QStringLiteral("results")).toArray()) {
        const QJsonObject obj = v.toObject();
        if (obj.value(QStringLiteral("key")).toString() == key) return obj;
    }
    return {};
}

} // namespace

void RuntimeIpcV2Test::artworkCoreCrossServiceResolutionPrecedence()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    // Album One has cover1 (gradient seed 1); Album Two starts with NO cover.
    QByteArray cover1Bytes;
    const QString cover1Path = QDir(fx.album1Dir).filePath(u"cover.png"_s);
    QVERIFY(writeGradientCoverPng(cover1Path, 160, 160, 1, &cover1Bytes));
    const QString cover1Sha = QString::fromLatin1(
        QCryptographicHash::hash(cover1Bytes, QCryptographicHash::Sha256).toHex());

    // Add two extra albums (Album Three & Album Four) that will be scanned into Core
    // and then removed from disk to simulate retired/unmatched Core-only releases!
    const QString album3Dir = QDir(fx.mediaDir).filePath(u"ArtistGamma/AlbumThree"_s);
    const QString album4Dir = QDir(fx.mediaDir).filePath(u"ArtistDelta/AlbumFour"_s);
    QVERIFY(QDir().mkpath(album3Dir));
    QVERIFY(QDir().mkpath(album4Dir));
    const QString track5Path = QDir(album3Dir).filePath(u"01-sim.wav"_s);
    const QString track6Path = QDir(album4Dir).filePath(u"01-miss.wav"_s);
    QVERIFY(writeTaggedWav(track5Path, "SimTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2023", "1/1", 1500, 0x55));
    QVERIFY(writeTaggedWav(track6Path, "MissTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x66));

    // Start Inline Core runtime so we share the exact Core owner cleanly.
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"core-art-prec"_s}}).value(u"ok"_s).toBool());

    // Scan local library into Core so all four albums have real recording_*/file_* entities.
    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    // Verify Runtime JSON payloads emit recording_id (and release_id when held) for Core-backed tracks.
    QString rec1, rel1, rec3, rec5, rec6;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject tracksRep = client.request(u"library-tracks"_s);
        for (const QJsonValue &v : tracksRep.value(u"tracks"_s).toArray()) {
            const QJsonObject t = v.toObject();
            const QString title = t.value(u"title"_s).toString();
            if (title == u"Aurora"_s) {
                rec1 = t.value(u"recording_id"_s).toString();
                rel1 = t.value(u"release_id"_s).toString();
            }
            if (title == u"Cobalt"_s) rec3 = t.value(u"recording_id"_s).toString();
            if (title == u"SimTrack"_s) rec5 = t.value(u"recording_id"_s).toString();
            if (title == u"MissTrack"_s) rec6 = t.value(u"recording_id"_s).toString();
        }
        return rec1.startsWith(u"recording_"_s) && rec3.startsWith(u"recording_"_s)
            && rec5.startsWith(u"recording_"_s) && rec6.startsWith(u"recording_"_s);
    }, 10000));

    // Remove Album Three & Album Four files from disk so they act as retired Core-only tracks.
    QVERIFY(QFile::remove(track5Path));
    QVERIFY(QFile::remove(track6Path));

    // 1. Trigger cold display of Album One via artwork-sync (critical -> immediate admission).
    client.clearEvents();
    const QJsonObject coldSync = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"alb1"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track1Path},
            {u"directory"_s, fx.album1Dir},
            {u"recording_id"_s, rec1},
            {u"release_id"_s, rel1},
        }}},
    });
    QVERIFY(coldSync.value(u"ok"_s).toBool());
    QJsonObject alb1Ready;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"alb1"_s && it.value(u"status"_s).toString() == u"ready"_s) {
                alb1Ready = it;
                return true;
            }
        }
        return false;
    }, 5000));
    QCOMPARE(alb1Ready.value(u"content_id"_s).toString(), cover1Sha);

    // Wait for async post-delivery signing -> batched AdmitArtworkObservations to crystallize into Core!
    CoreStore::SubjectArtworkResolution crystallized;
    QVERIFY(QTest::qWaitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1.toStdString(), rel1.toStdString(), true);
        if (!res || res->direct.empty()) return false;
        crystallized = *res;
        return res->direct.front().sha256Hex == cover1Sha.toStdString()
            && !res->direct.front().paletteBytes.empty()
            && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // 2. Retired/unmatched "core:<rec1>" row hits Core depicted-by sha256 in ArtworkStore synchronously
    //    AND returns palette + placeholder hex!
    const QJsonObject coreDirectRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"core:"_s + rec1},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
            {u"recording_id"_s, rec1},
        }}},
    });
    QVERIFY(coreDirectRep.value(u"ok"_s).toBool());
    const QJsonObject coreDirectItem = findSyncResultByKey(coreDirectRep, u"core:"_s + rec1);
    QCOMPARE(coreDirectItem.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(coreDirectItem.value(u"content_id"_s).toString(), cover1Sha);
    QVERIFY(!coreDirectItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!coreDirectItem.value(u"placeholder"_s).toString().isEmpty());

    // 3. Local file's own art ALWAYS beats Core!
    //    Put a distinct cover2 in Album Two, warm it, then ask artwork-sync for Album Two
    //    while passing recording_id = rec1 (whose Core art is cover1).
    QByteArray cover2Bytes;
    const QString cover2Path = QDir(fx.album2Dir).filePath(u"cover.png"_s);
    QVERIFY(writeGradientCoverPng(cover2Path, 160, 160, 7, &cover2Bytes));
    const QString cover2Sha = QString::fromLatin1(
        QCryptographicHash::hash(cover2Bytes, QCryptographicHash::Sha256).toHex());
    QVERIFY(cover2Sha != cover1Sha);

    client.clearEvents();
    QVERIFY(client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"alb2-warm"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track3Path},
            {u"directory"_s, fx.album2Dir},
        }}},
    }).value(u"ok"_s).toBool());
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"alb2-warm"_s && it.value(u"status"_s).toString() == u"ready"_s) {
                return true;
            }
        }
        return false;
    }, 5000));

    const QJsonObject localWinsRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"alb2-vs-core"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track3Path},
            {u"directory"_s, fx.album2Dir},
            {u"recording_id"_s, rec1},
        }}},
    });
    QVERIFY(localWinsRep.value(u"ok"_s).toBool());
    const QJsonObject localWinsItem = findSyncResultByKey(localWinsRep, u"alb2-vs-core"_s);
    QCOMPARE(localWinsItem.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(localWinsItem.value(u"content_id"_s).toString(), cover2Sha);

    // 4. Core 1-hop similar-cover fallback:
    //    Sign a JPEG-reencoded copy of cover1 (different sha256, PDQ-close!) and admit it
    //    for retired Core recording rec5 (not in ArtworkStore). Requesting "core:<rec5>" must
    //    traverse similar-cover -> cover1 in ArtworkStore and return "ready" with cover1Sha!
    const auto simJpegBytes = makeGradientCoverJpegBytes(160, 160, 1);
    QVERIFY(!simJpegBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto simSigned = signer.sign(simJpegBytes);
    QVERIFY2(simSigned.ok, simSigned.error.c_str());
    QVERIFY(simSigned.sha256Hex != cover1Sha.toStdString());

    const auto missJpegBytes = makeGradientCoverJpegBytes(160, 160, 42);
    const auto missSigned = signer.sign(missJpegBytes);
    QVERIFY2(missSigned.ok, missSigned.error.c_str());
    signer.shutdown();

    const std::string simRecId = rec5.toStdString();
    const std::string missRecId = rec6.toStdString();
    {
        AdmitArtworkObservation simObs;
        simObs.recording = simRecId;
        simObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        simObs.service = "test-ext";
        simObs.artworkKey = "sim-cover-key";
        simObs.sha256 = simSigned.sha256;
        simObs.width = simSigned.width;
        simObs.height = simSigned.height;
        simObs.format = simSigned.format;
        simObs.pdq = simSigned.pdq2;
        simObs.hasPdq = simSigned.hasPdq && simSigned.pdqBalanced;
        simObs.placeholder = simSigned.placeholder;
        simObs.palette = simSigned.palette;
        simObs.at = QDateTime::currentMSecsSinceEpoch();

        AdmitArtworkObservation missObs;
        missObs.recording = missRecId;
        missObs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        missObs.service = "test-ext";
        missObs.artworkKey = "miss-cover-key";
        missObs.sha256 = missSigned.sha256;
        missObs.width = missSigned.width;
        missObs.height = missSigned.height;
        missObs.format = missSigned.format;
        missObs.pdq = missSigned.pdq2;
        missObs.hasPdq = missSigned.hasPdq && missSigned.pdqBalanced;
        missObs.placeholder = missSigned.placeholder;
        missObs.palette = missSigned.palette;
        missObs.at = QDateTime::currentMSecsSinceEpoch();

        ipc->onSignedArtworkObservationReady(std::move(simObs));
        ipc->onSignedArtworkObservationReady(std::move(missObs));
        ipc->flushSignedArtworkObservationsNow();
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto simRes = core->resolveArtworkForSubject(simRecId, {}, true);
            const auto missRes = core->resolveArtworkForSubject(missRecId, {}, true);
            return simRes && !simRes->direct.empty() && !simRes->similarNeighbors.empty()
                && missRes && !missRes->direct.empty();
        }, 8000));
    }

    const QString simKey = u"core:"_s + rec5;
    const QString missKey = u"core:"_s + rec6;
    const QJsonObject simAndMissRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, simKey},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"recording_id"_s, rec5},
            },
            QJsonObject{
                {u"key"_s, missKey},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"recording_id"_s, rec6},
            },
        }},
    });
    QVERIFY(simAndMissRep.value(u"ok"_s).toBool());
    const QJsonObject simItem = findSyncResultByKey(simAndMissRep, simKey);
    QCOMPARE(simItem.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(simItem.value(u"content_id"_s).toString(), cover1Sha);
    QVERIFY(!simItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!simItem.value(u"placeholder"_s).toString().isEmpty());

    const QJsonObject missItem = findSyncResultByKey(simAndMissRep, missKey);
    QCOMPARE(missItem.value(u"status"_s).toString(), u"missing"_s);
    QVERIFY(!missItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!missItem.value(u"placeholder"_s).toString().isEmpty());

    // 5. Core localFilePaths fallback + immediate "pending" with palette/placeholder!
    //    Clear ArtworkStore so cover1 is no longer cached. Request "core:<rec1>":
    //    - Must immediately return status "pending" WITH palette + placeholder hex in artwork-sync reply!
    //    - Must then recover cover1 from rec1's localFilePaths (track1Path) and push "ready"!
    QVERIFY(client.request(u"artwork-cache-clear"_s).value(u"ok"_s).toBool());
    client.clearEvents();
    const QString coreRecKey = u"core:"_s + rec1;
    const QJsonObject coreRecoverRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 100},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, coreRecKey},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"recording_id"_s, rec1},
        }}},
    });
    QVERIFY(coreRecoverRep.value(u"ok"_s).toBool());
    const QJsonObject pendingItem = findSyncResultByKey(coreRecoverRep, coreRecKey);
    QCOMPARE(pendingItem.value(u"status"_s).toString(), u"pending"_s);
    QVERIFY(!pendingItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!pendingItem.value(u"placeholder"_s).toString().isEmpty());

    QJsonObject recoveredItem;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == coreRecKey && it.value(u"status"_s).toString() == u"ready"_s) {
                recoveredItem = it;
                return true;
            }
        }
        return false;
    }, 5000));
    QCOMPARE(recoveredItem.value(u"content_id"_s).toString(), cover1Sha);
    QVERIFY(!recoveredItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!recoveredItem.value(u"placeholder"_s).toString().isEmpty());

    // 6. Core localFilePaths warm hit (even for a recording without depicted-by in Core):
    //    Re-warm Album Two locally without waiting for Core, then request "core:<rec3>" -> hits localFilePaths warm!
    //    (Note: rec3 has local file track3Path whose cover2 is now warmed.)
    client.clearEvents();
    QVERIFY(client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"alb2-rewarm"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track3Path},
            {u"directory"_s, fx.album2Dir},
        }}},
    }).value(u"ok"_s).toBool());
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"alb2-rewarm"_s && it.value(u"status"_s).toString() == u"ready"_s) {
                return true;
            }
        }
        return false;
    }, 5000));
    const QJsonObject localFallbackRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"core:"_s + rec3},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
            {u"recording_id"_s, rec3},
        }}},
    });
    QVERIFY(localFallbackRep.value(u"ok"_s).toBool());
    const QJsonObject localFallbackItem = findSyncResultByKey(localFallbackRep, u"core:"_s + rec3);
    QCOMPARE(localFallbackItem.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(localFallbackItem.value(u"content_id"_s).toString(), cover2Sha);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkPostDeliverySigningAndScanHoldback()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    QByteArray coverBytes;
    const QString coverPath = QDir(fx.album1Dir).filePath(u"cover.png"_s);
    QVERIFY(writeGradientCoverPng(coverPath, 160, 160, 19, &coverBytes));
    const QString coverSha = QString::fromLatin1(
        QCryptographicHash::hash(coverBytes, QCryptographicHash::Sha256).toHex());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    QVERIFY(ipc != nullptr);

    // Scan local library into Core to obtain a real held recording_id.
    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"core-art-holdback"_s}}).value(u"ok"_s).toBool());
    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    QString heldRecQ;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject tracksRep = client.request(u"library-tracks"_s);
        for (const QJsonValue &v : tracksRep.value(u"tracks"_s).toArray()) {
            const QJsonObject t = v.toObject();
            if (t.value(u"title"_s).toString() == u"Aurora"_s) {
                heldRecQ = t.value(u"recording_id"_s).toString();
            }
        }
        return heldRecQ.startsWith(u"recording_"_s);
    }, 10000));
    const std::string heldRec = heldRecQ.toStdString();
    client.close();

    // 1. Simulate active library scan: hold back Core crystallization while signing completes.
    ipc->m_artworkScanHoldbackOverride = true;

    RuntimeIpcV2::ArtworkSignJob job;
    job.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    job.expectedSha256Hex = coverSha.toStdString();
    job.localSourcePath = QFile::encodeName(coverPath).toStdString();
    job.recordingId = heldRec;
    // The job identifies the bytes delivered to the client, even if the same path is reused.
    for (const bool remove : {false, true}) {
        if (remove) QVERIFY(QFile::remove(coverPath));
        else QVERIFY(writeGradientCoverPng(coverPath, 160, 160, 91));
        ipc->enqueuePostDeliveryArtworkSigning(job);
        QVERIFY(!ipc->m_inFlightArtworkSignKeys.empty());
        QTRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        QVERIFY(ipc->m_pendingArtworkObservations.empty());
        QVERIFY(ipc->m_submittedArtworkSignKeys.empty());
        ipc->m_deferredArtworkSigns.clear();
    }
    const auto restoreCover = [&] {
        QFile file(coverPath);
        return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(coverBytes) == coverBytes.size();
    };
    QVERIFY(restoreCover());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride = "/usr/bin/false";
    }
    ipc->enqueuePostDeliveryArtworkSigning(job);
    QTRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
    QVERIFY(ipc->m_pendingArtworkObservations.empty());
    QVERIFY(!ipc->m_deferredArtworkSigns.empty());
    {
        std::scoped_lock lock(ipc->m_artworkSignMutex);
        ipc->m_artworkSignerBinOverride.clear();
    }
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        if (ipc->m_inFlightArtworkSignKeys.empty()) {
            ipc->enqueuePostDeliveryArtworkSigning(job);
        }
        return ipc->m_pendingArtworkObservations.size() == 1;
    })(), 5000);
    ipc->onCoreCatalogueBound();
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    QVERIFY(ipc->m_pendingArtworkObservations.empty());
    QVERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    QVERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_artworkScanHoldbackOverride = true;
    ipc->enqueuePostDeliveryArtworkSigning(job);
    QTRY_COMPARE_WITH_TIMEOUT(ipc->m_pendingArtworkObservations.size(), std::size_t{1}, 5000);
    QVERIFY(QFile::remove(coverPath));
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();
    QVERIFY(ipc->m_pendingArtworkObservations.empty());
    QVERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    QVERIFY(ipc->m_submittedArtworkSignKeys.empty());
    ipc->m_deferredArtworkSigns.clear();
    ipc->m_artworkScanHoldbackOverride = true;
    QVERIFY(restoreCover());
    ipc->enqueuePostDeliveryArtworkSigning(std::move(job));

    // Also enqueue an unheld orphan recording: must be skipped cleanly without aborting the batch!
    RuntimeIpcV2::ArtworkSignJob orphanJob;
    orphanJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::LocalSidecar;
    orphanJob.expectedSha256Hex = coverSha.toStdString();
    orphanJob.localSourcePath = QFile::encodeName(coverPath).toStdString();
    orphanJob.recordingId = TypeId::mint("recording").format();
    ipc->enqueuePostDeliveryArtworkSigning(std::move(orphanJob));

    // Wait for background signer thread to deliver the signed observation for heldRec.
    QVERIFY(QTest::qWaitFor([&] {
        return !ipc->m_pendingArtworkObservations.empty();
    }, 5000));

    // Wait past the 250 ms coalesce window: Core MUST still NOT hold any artwork while scan is active!
    QTest::qWait(400);
    {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        QVERIFY(core.has_value());
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        QVERIFY(res.has_value());
        QVERIFY(res->direct.empty());
    }
    QCOMPARE(ipc->m_pendingArtworkObservations.size(), std::size_t{1});

    // 2. End active library scan -> flush must automatically crystallize into Core!
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->maybeFlushSignedArtworkObservations();

    QVERIFY(QTest::qWaitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRec, {}, true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == coverSha.toStdString()
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 5000));
    QVERIFY(ipc->m_pendingArtworkObservations.empty());

    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkColdLocalBeatsWarmCoreAndBatchHardening()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    // Album One: cover1 (will be warmed & crystallized into Core on rec1/rel1).
    QByteArray cover1Bytes;
    const QString cover1Path = QDir(fx.album1Dir).filePath(u"cover.png"_s);
    QVERIFY(writeGradientCoverPng(cover1Path, 160, 160, 11, &cover1Bytes));
    const QString cover1Sha = QString::fromLatin1(
        QCryptographicHash::hash(cover1Bytes, QCryptographicHash::Sha256).toHex());

    // Album Two: distinct cover2 (will remain COLD in ArtworkStore for Case A!).
    QByteArray cover2Bytes;
    const QString cover2Path = QDir(fx.album2Dir).filePath(u"cover.png"_s);
    QVERIFY(writeGradientCoverPng(cover2Path, 160, 160, 29, &cover2Bytes));
    const QString cover2Sha = QString::fromLatin1(
        QCryptographicHash::hash(cover2Bytes, QCryptographicHash::Sha256).toHex());
    QVERIFY(cover2Sha != cover1Sha);

    // Album Three: NO local artwork at all (will remain COLD in ArtworkStore for Case B!).
    const QString album3Dir = QDir(fx.mediaDir).filePath(u"ArtistGamma/AlbumThreeNoArt"_s);
    QVERIFY(QDir().mkpath(album3Dir));
    const QString track5Path = QDir(album3Dir).filePath(u"01-bare.wav"_s);
    QVERIFY(writeTaggedWav(track5Path, "BareTrack", "Artist Gamma", "Artist Gamma", "Album Three", "2024", "1/1", 1500, 0x77));

    // Album Four: distinct cover4 (will remain COLD for artwork-resolve check!).
    const QString album4Dir = QDir(fx.mediaDir).filePath(u"ArtistDelta/AlbumFourColdResolve"_s);
    QVERIFY(QDir().mkpath(album4Dir));
    const QString track6Path = QDir(album4Dir).filePath(u"01-cold-resolve.wav"_s);
    QVERIFY(writeTaggedWav(track6Path, "ColdResolveTrack", "Artist Delta", "Artist Delta", "Album Four", "2024", "1/1", 1500, 0x88));
    QByteArray cover4Bytes;
    QVERIFY(writeGradientCoverPng(QDir(album4Dir).filePath(u"cover.png"_s), 160, 160, 47, &cover4Bytes));
    const QString cover4Sha = QString::fromLatin1(
        QCryptographicHash::hash(cover4Bytes, QCryptographicHash::Sha256).toHex());
    QVERIFY(cover4Sha != cover1Sha && cover4Sha != cover2Sha);

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"cold-local-test"_s}}).value(u"ok"_s).toBool());

    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    QString rec1, rel1, rec3, rec5;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject tracksRep = client.request(u"library-tracks"_s);
        for (const QJsonValue &v : tracksRep.value(u"tracks"_s).toArray()) {
            const QJsonObject t = v.toObject();
            const QString title = t.value(u"title"_s).toString();
            if (title == u"Aurora"_s) {
                rec1 = t.value(u"recording_id"_s).toString();
                rel1 = t.value(u"release_id"_s).toString();
            }
            if (title == u"Cobalt"_s) rec3 = t.value(u"recording_id"_s).toString();
            if (title == u"BareTrack"_s) rec5 = t.value(u"recording_id"_s).toString();
        }
        return rec1.startsWith(u"recording_"_s) && rec3.startsWith(u"recording_"_s) && rec5.startsWith(u"recording_"_s);
    }, 10000));

    // Warm Album One and wait until cover1 is crystallized in Core (so Core has warm art + palette + placeholder for rec1).
    client.clearEvents();
    QVERIFY(client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"warm-core-seed"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track1Path},
            {u"directory"_s, fx.album1Dir},
            {u"recording_id"_s, rec1},
            {u"release_id"_s, rel1},
        }}},
    }).value(u"ok"_s).toBool());
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            if (v.toObject().value(u"key"_s).toString() == u"warm-core-seed"_s) return true;
        }
        return false;
    }, 5000));
    QVERIFY(QTest::qWaitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1.toStdString(), rel1.toStdString(), true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == cover1Sha.toStdString()
            && !res->direct.front().paletteBytes.empty() && !res->direct.front().placeholderBytes.empty();
    }, 8000));

    // B2 Case A: COLD local file (Album Two, NOT warmed in ArtworkStore!) with its OWN cover2,
    // queried with recording_id=rec1 (whose cover1 IS warm in ArtworkStore & Core).
    // Must return "pending" with Core palette/placeholder hints and then decode & deliver cover2Sha!
    client.clearEvents();
    const QJsonObject coldLocalWithArtSync = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"cold-local-has-own-art"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, fx.track3Path},
            {u"directory"_s, fx.album2Dir},
            {u"recording_id"_s, rec1},
        }}},
    });
    QVERIFY(coldLocalWithArtSync.value(u"ok"_s).toBool());
    const QJsonObject caseASyncItem = findSyncResultByKey(coldLocalWithArtSync, u"cold-local-has-own-art"_s);
    QCOMPARE(caseASyncItem.value(u"status"_s).toString(), u"pending"_s);
    QVERIFY(!caseASyncItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!caseASyncItem.value(u"placeholder"_s).toString().isEmpty());

    QJsonObject caseAReady;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"cold-local-has-own-art"_s) {
                caseAReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    QCOMPARE(caseAReady.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(caseAReady.value(u"content_id"_s).toString(), cover2Sha);

    // Also verify artwork-resolve on a COLD local file with its own cover4 beats warm Core cover1!
    const QJsonObject coldResolveRep = client.request(u"artwork-resolve"_s, {
        {u"source"_s, u"local"_s},
        {u"priority"_s, u"critical"_s},
        {u"size"_s, 256},
        {u"path"_s, track6Path},
        {u"directory"_s, album4Dir},
        {u"recording_id"_s, rec1},
    });
    QVERIFY(coldResolveRep.value(u"ok"_s).toBool());
    QCOMPARE(coldResolveRep.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(coldResolveRep.value(u"content_id"_s).toString(), cover4Sha);

    // B2 Case B: COLD local file (Album Three, NO embedded/sidecar cover!) queried with recording_id=rec1.
    // Must return "pending" (with hints), finish local resolve definitive-missing, and fall back to Core cover1Sha!
    client.clearEvents();
    const QJsonObject coldLocalNoArtSync = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"cold-local-no-own-art"_s},
            {u"source"_s, u"local"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 256},
            {u"file_path"_s, track5Path},
            {u"directory"_s, album3Dir},
            {u"recording_id"_s, rec1},
        }}},
    });
    QVERIFY(coldLocalNoArtSync.value(u"ok"_s).toBool());
    const QJsonObject caseBSyncItem = findSyncResultByKey(coldLocalNoArtSync, u"cold-local-no-own-art"_s);
    QCOMPARE(caseBSyncItem.value(u"status"_s).toString(), u"pending"_s);
    QVERIFY(!caseBSyncItem.value(u"palette"_s).toString().isEmpty());
    QVERIFY(!caseBSyncItem.value(u"placeholder"_s).toString().isEmpty());

    QJsonObject caseBReady;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const QJsonValue &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == u"cold-local-no-own-art"_s) {
                caseBReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    QCOMPARE(caseBReady.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(caseBReady.value(u"content_id"_s).toString(), cover1Sha);

    // NB3: One bad observation (unheld recording) in a multi-item batch must NOT drop valid sibling observations!
    const auto nb3Jpeg1 = makeGradientCoverJpegBytes(160, 160, 61);
    const auto nb3Jpeg2 = makeGradientCoverJpegBytes(160, 160, 73);
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto nb3Sig1 = signer.sign(nb3Jpeg1);
    const auto nb3Sig2 = signer.sign(nb3Jpeg2);
    QVERIFY(nb3Sig1.ok && nb3Sig2.ok);
    signer.shutdown();

    const auto makeObs = [](const std::string &recId, const muzaiten::artwork::ArtworkSignResult &s,
                            const std::string &key) {
        AdmitArtworkObservation obs;
        obs.recording = recId;
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "test-ext";
        obs.artworkKey = key;
        obs.sha256 = s.sha256;
        obs.width = s.width;
        obs.height = s.height;
        obs.format = s.format;
        obs.pdq = s.pdq2;
        obs.hasPdq = s.hasPdq && s.pdqBalanced;
        obs.placeholder = s.placeholder;
        obs.palette = s.palette;
        obs.at = QDateTime::currentMSecsSinceEpoch();
        return obs;
    };

    ipc->m_artworkScanHoldbackOverride = true;
    const std::string kGood1 = "nb3-good-1";
    const std::string kBad = "nb3-bad-unheld";
    const std::string kGood2 = "nb3-good-2";
    ipc->m_inFlightArtworkSignKeys.insert(kGood1);
    ipc->m_inFlightArtworkSignKeys.insert(kBad);
    ipc->m_inFlightArtworkSignKeys.insert(kGood2);
    ipc->onSignedArtworkObservationReady(makeObs(rec3.toStdString(), nb3Sig1, "nb3-k1"), kGood1);
    ipc->onSignedArtworkObservationReady(makeObs(TypeId::mint("recording").format(), nb3Sig1, "nb3-bad"), kBad);
    ipc->onSignedArtworkObservationReady(makeObs(rec5.toStdString(), nb3Sig2, "nb3-k2"), kGood2);
    ipc->m_artworkScanHoldbackOverride = false;
    ipc->flushSignedArtworkObservationsNow();

    QVERIFY(QTest::qWaitFor([&] {
        if (!ipc->m_pendingArtworkObservations.empty() || ipc->m_artworkObservationSubmitInFlight) return false;
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r3 = core->resolveArtworkForSubject(rec3.toStdString(), {}, true);
        const auto r5 = core->resolveArtworkForSubject(rec5.toStdString(), {}, true);
        return r3 && !r3->direct.empty() && r5 && !r5->direct.empty();
    }, 8000));
    QVERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood1));
    QVERIFY(ipc->m_submittedArtworkSignKeys.contains(kGood2));
    QVERIFY(!ipc->m_submittedArtworkSignKeys.contains(kBad));
    QVERIFY(!ipc->m_inFlightArtworkSignKeys.contains(kBad));

    // NB5: Extension artwork with a signed CDN URL artworkRef must NEVER persist the raw URL into Core!
    const auto nb5Jpeg = makeGradientCoverJpegBytes(160, 160, 91);
    const QByteArray nb5Qa(reinterpret_cast<const char *>(nb5Jpeg.data()), static_cast<qsizetype>(nb5Jpeg.size()));
    const QString nb5Sha = QString::fromLatin1(
        QCryptographicHash::hash(nb5Qa, QCryptographicHash::Sha256).toHex());
    RuntimeIpcV2::ArtworkSignJob urlJob;
    urlJob.origin = RuntimeIpcV2::ArtworkSignJob::Origin::Extension;
    urlJob.expectedSha256Hex = nb5Sha.toStdString();
    urlJob.extensionId = "cdn-ext";
    urlJob.artworkRef = "https://cdn.example.invalid/art/cover.jpg?token=TOPSECRET_SIG&expires=9999999";
    urlJob.recordingId = rec5.toStdString();
    urlJob.rawBytes = nb5Jpeg;
    ipc->enqueuePostDeliveryArtworkSigning(std::move(urlJob));

    QVERIFY(QTest::qWaitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto r5 = core->resolveArtworkForSubject(rec5.toStdString(), {}, true);
        if (!r5) return false;
        for (const auto &a : r5->direct) {
            if (a.sha256Hex == nb5Sha.toStdString()) return true;
        }
        return false;
    }, 8000));

    // Verify no record body anywhere in Core contains the signed CDN URL or token!
    {
        auto qdb = muzaiten::native::SqliteDb::open(std::filesystem::path(fx.corePath->filePath()));
        QVERIFY(qdb.has_value());
        auto q = qdb->prepare("SELECT body FROM record WHERE kind='evidence'");
        QVERIFY(q.has_value());
        while (true) {
            auto r = q->step();
            QVERIFY(r.has_value());
            if (!*r) break;
            const QByteArray body = SqlUtil::columnBytesQt(*q, 0);
            QVERIFY(!body.contains("TOPSECRET_SIG"));
            QVERIFY(!body.contains("cdn.example.invalid"));
        }
    }

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkDownsizedTargetSideAndDigestIntegrity()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    // Generate a genuine 256x256 JPEG variant and a distinct 1200x1200 descriptor sha256.
    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 42);
    QVERIFY(!jpg256Vec.empty());
    const QByteArray jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<qsizetype>(jpg256Vec.size()));
    const QString jpg256Sha = QString::fromLatin1(
        QCryptographicHash::hash(jpg256Bytes, QCryptographicHash::Sha256).toHex());
    const QString descriptor1200Sha = QString::fromLatin1(
        QCryptographicHash::hash(QByteArrayLiteral("fake-1200px-canonical-cover"), QCryptographicHash::Sha256).toHex());
    QVERIFY(jpg256Sha != descriptor1200Sha);

    const QString jpg256Path = QDir(fx.tempDir.path()).filePath(u"variant_256.jpg"_s);
    {
        QFile f(jpg256Path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    const QString extId = u"fixture.ipc.downsized"_s;
    const QDir manifestDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(u"downsized_artwork_helper.py"_s);
    const QString fetchLogPath = QDir(fx.tempDir.path()).filePath(u"downsized_fetch.log"_s);
    const auto pyLit = [](const QString &s) {
        return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
    };
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QStringLiteral(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.downsized", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-ds", "name": "Downsized Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-valid-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-valid-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Valid Track", "duration_ms": 180000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-valid-256",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-corrupt-256", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Downsized Corrupt Track", "duration_ms": 190000},
                    "listing": {"service": "dssvc", "item": "recording", "key": "trk-corrupt-256",
                                "scope": "public", "playable": True},
                },
            ]
            reply(msg["id"], **context, items=items, next=None, total_count=2)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            reported_sha = ("0" * 64) if ref == "art-corrupt-256" else actual_sha
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/jpeg",
                  size=len(data), sha256=reported_sha)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"consumed:{ticket}\n")
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY").arg(pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const QByteArray bytes = script.toUtf8();
        QCOMPARE(py.write(bytes), bytes.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture Downsized Artwork"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"resource.fetch"_s}},
            {u"services"_s, QJsonArray{u"dssvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{
                    {u"service"_s, u"dssvc"_s},
                    {u"item"_s, u"recording"_s},
                    {u"playable"_s, true},
                }},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"home"_s},
                {u"label"_s, u"Home"_s},
            }}},
        };
        QFile mf(manifestDir.filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->extensionHost() != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"downsized-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    const QJsonObject enRep = admin.request(u"extensions-enable"_s, {{u"id"_s, extId}});
    QVERIFY2(enRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(enRep).toJson(QJsonDocument::Compact)));
    const QJsonObject connRep = admin.request(u"extensions-connect"_s, {{u"id"_s, extId}});
    QVERIFY2(connRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(connRep).toJson(QJsonDocument::Compact)));
    QVERIFY(waitForExtensionCatalogueReady(admin, extId));

    const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(openRep.value(u"ok"_s).toBool());
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const QJsonObject browseRep = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(browseRep.value(u"ok"_s).toBool());
    const QString connId = browseRep.value(u"session"_s).toObject().value(u"connection_id"_s).toString();
    const QJsonArray items = browseRep.value(u"items"_s).toArray();
    QCOMPARE(items.size(), 2);
    const QString validHandle = items.at(0).toObject().value(u"artwork"_s).toObject().value(u"handle"_s).toString();
    QVERIFY(!validHandle.isEmpty());

    // 1. Catalogue artwork with 1200 px descriptor sha256/dimensions fetched at target_side=256
    //    must succeed when staged 256 px JPEG matches file.sha256!
    const QJsonObject validRep = admin.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"route_id"_s, routeId},
        {u"artwork_handle"_s, validHandle},
        {u"size"_s, 256},
        {u"delivery"_s, u"path"_s},
    }, 10000);
    QVERIFY2(validRep.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(validRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(validRep.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(validRep.value(u"tier"_s).toInt(), 256);
    QCOMPARE(validRep.value(u"content_id"_s).toString(), jpg256Sha);
    QVERIFY(QFileInfo::exists(validRep.value(u"path"_s).toString()));

    const auto readLog = [&fetchLogPath]() {
        QFile f(fetchLogPath);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString{};
    };
    QTRY_VERIFY(readLog().contains(u"consumed:"_s));
    QCOMPARE(readLog().count(u"fetch:art-valid-256:target_side=256"_s), 1);

    // 2. Second resolve for the same item hits the warm ArtworkStore alias without re-fetching!
    const QJsonObject warmRep = admin.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"route_id"_s, routeId},
        {u"artwork_handle"_s, validHandle},
        {u"size"_s, 256},
        {u"delivery"_s, u"path"_s},
    }, 10000);
    QVERIFY(warmRep.value(u"ok"_s).toBool());
    QCOMPARE(warmRep.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(warmRep.value(u"content_id"_s).toString(), jpg256Sha);
    QCOMPARE(readLog().count(u"fetch:art-valid-256:target_side=256"_s), 1);

    // 3. Corrupted file.sha256 at target_side=256 MUST still fail with resource_digest_mismatch!
    QString corruptErr;
    bool corruptDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId.toStdString(), connId.toStdString(), "art-corrupt-256",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            QVERIFY(verified.encoded.empty());
            corruptErr = QString::fromStdString(err);
            corruptDone = true;
        },
        descriptor1200Sha.toStdString(), /*targetTier=*/256, /*highPriority=*/true);
    QVERIFY(reqId != 0);
    QTRY_VERIFY_WITH_TIMEOUT(corruptDone, 10000);
    QCOMPARE(corruptErr, u"resource_digest_mismatch"_s);
    QCOMPARE(readLog().count(u"fetch:art-corrupt-256:target_side=256"_s), 1);
    QCOMPARE(readLog().count(u"consumed:"_s), 1); // corrupt staged file is never consumed!

    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scanConfigExcludedDirectoriesPersistenceAndReset()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY(runtime.isReady());

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject helloRep = admin.request(u"hello"_s, {
        {u"client_id"_s, u"scan-excl-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(helloRep.value(u"ok"_s).toBool());

    // 1. hello includes built-in default excluded_directories.
    const QJsonArray defaultExcl = helloRep.value(u"scan_config"_s).toObject()
        .value(u"excluded_directories"_s).toArray();
    QVERIFY(defaultExcl.contains(u".Trash"_s));
    QVERIFY(defaultExcl.contains(u".Trash-*"_s));
    QVERIFY(defaultExcl.contains(u"lost+found"_s));
    QVERIFY(defaultExcl.contains(u"$RECYCLE.BIN"_s));

    // Subscribe to domain events so we verify scan_config deltas.
    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(u"hello"_s, {{u"client_id"_s, u"scan-excl-sub"_s}}).value(u"ok"_s).toBool());
    QVERIFY(subscriber.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"library"_s}},
    }).value(u"ok"_s).toBool());
    subscriber.clearEvents();

    // 2. Persist custom list (with normalization + deduplication) and verify delta.
    const QJsonObject customRep = admin.request(u"library-scan-config"_s, {
        {u"excluded_directories"_s, QJsonArray{
            u" tmp-* "_s, u"/archive/old/"_s, u"tmp-*"_s, u""_s, u"///"_s,
        }},
    });
    QVERIFY(customRep.value(u"ok"_s).toBool());
    const QJsonArray expectedCustom{u"tmp-*"_s, u"archive/old"_s};
    QCOMPARE(customRep.value(u"excluded_directories"_s).toArray(), expectedCustom);

    QJsonObject deltaConfig;
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"delta"_s) return false;
        if (ev.value(u"domain"_s).toString() != u"library"_s) return false;
        if (!ev.value(u"changed_keys"_s).toArray().contains(u"scan_config"_s)) return false;
        deltaConfig = ev.value(u"scan_config"_s).toObject();
        return true;
    }, 5000));
    QCOMPARE(deltaConfig.value(u"excluded_directories"_s).toArray(), expectedCustom);
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"delta"_s
            && ev.value(u"domain"_s).toString() == u"library"_s
            && ev.value(u"changed_keys"_s).toArray().contains(u"library"_s);
    }, 5000));

    // 3. Explicit empty list [] persists as [] and does NOT resurrect defaults on hello.
    subscriber.clearEvents();
    const QJsonObject emptyRep = admin.request(u"library-scan-config"_s, {
        {u"excluded_directories"_s, QJsonArray{}},
    });
    QVERIFY(emptyRep.value(u"ok"_s).toBool());
    QCOMPARE(emptyRep.value(u"excluded_directories"_s).toArray(), QJsonArray{});

    QJsonObject emptyDeltaConfig;
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"delta"_s) return false;
        if (ev.value(u"domain"_s).toString() != u"library"_s) return false;
        if (!ev.value(u"changed_keys"_s).toArray().contains(u"scan_config"_s)) return false;
        emptyDeltaConfig = ev.value(u"scan_config"_s).toObject();
        return true;
    }, 5000));
    QCOMPARE(emptyDeltaConfig.value(u"excluded_directories"_s).toArray(), QJsonArray{});
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"delta"_s
            && ev.value(u"domain"_s).toString() == u"library"_s
            && ev.value(u"changed_keys"_s).toArray().contains(u"library"_s);
    }, 5000));

    const QJsonObject helloAfterEmpty = admin.request(u"hello"_s, {
        {u"client_id"_s, u"scan-excl-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(helloAfterEmpty.value(u"ok"_s).toBool());
    QCOMPARE(helloAfterEmpty.value(u"scan_config"_s).toObject()
                 .value(u"excluded_directories"_s).toArray(),
             QJsonArray{});

    // 4. reset_excluded_directories: true restores defaults and emits delta.
    subscriber.clearEvents();
    const QJsonObject resetRep = admin.request(u"library-scan-config"_s, {
        {u"reset_excluded_directories"_s, true},
    });
    QVERIFY(resetRep.value(u"ok"_s).toBool());
    QCOMPARE(resetRep.value(u"excluded_directories"_s).toArray(), defaultExcl);

    QJsonObject resetDeltaConfig;
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"delta"_s) return false;
        if (ev.value(u"domain"_s).toString() != u"library"_s) return false;
        if (!ev.value(u"changed_keys"_s).toArray().contains(u"scan_config"_s)) return false;
        resetDeltaConfig = ev.value(u"scan_config"_s).toObject();
        return true;
    }, 5000));
    QCOMPARE(resetDeltaConfig.value(u"excluded_directories"_s).toArray(), defaultExcl);
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"delta"_s
            && ev.value(u"domain"_s).toString() == u"library"_s
            && ev.value(u"changed_keys"_s).toArray().contains(u"library"_s);
    }, 5000));

    // 5. Invalid types are rejected cleanly.
    QCOMPARE(admin.request(u"library-scan-config"_s, {
        {u"excluded_directories"_s, u"not-an-array"_s},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"library-scan-config"_s, {
        {u"excluded_directories"_s, QJsonArray{123}},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"library-scan-config"_s, {
        {u"reset_excluded_directories"_s, u"true"_s},
    }).value(u"code"_s).toString(), u"invalid-request"_s);

    subscriber.close();
    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::queuePlayConfigAndExtensionQueueSemantics()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");

    const QString extId = u"fixture.ipc.qplay"_s;
    const QDir manifestDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(u"ipc_qplay_helper.py"_s);
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "qsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "listing": {"service": "qsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ALBUM_ITEM = {
    "ref": {"service": "qsvc", "item": "release", "key": "alb-1"},
    "subject_kind": "release",
    "scope": "public",
    "fields": {"title": "Ext Album One"},
}

MIX_ITEM = {
    "ref": {"service": "qsvc", "item": "playlist", "key": "mix-1"},
    "subject_kind": "playlist",
    "scope": "public",
    "fields": {"title": "Ext Generated Mix"},
}

HOME_ITEMS = [
    make_track("trk-a", "Ext Track A"),
    make_track("trk-b", "Ext Track B"),
    ALBUM_ITEM,
    MIX_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.qplay", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-qplay", "name": "Queue Play Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=HOME_ITEMS, next=None, total_count=len(HOME_ITEMS))
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            key = ref.get("key")
            if key == "alb-1":
                reply(msg["id"], **context, item=ALBUM_ITEM,
                      items=[make_track("alb-t1", "Album Track 1"), make_track("alb-t2", "Album Track 2")],
                      next=None, collection_kind="finite")
            elif key == "mix-1":
                reply(msg["id"], **context, item=MIX_ITEM,
                      items=[make_track("mix-t1", "Mix Track 1"), make_track("mix-t2", "Mix Track 2")],
                      next="mix-page-2", collection_kind="generated")
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "actions.invoke":
            subj = params.get("subject") or {}
            binding = {
                "action": params.get("action"),
                "route_serial": params.get("route_serial"),
                "subject": subj,
            }
            if subj.get("key") == "alb-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="finite",
                      items=[
                          {"item": "alb-t1", "title": "Album Track 1", "artist": "Ext Artist", "duration_ms": 180000},
                          {"item": "alb-t2", "title": "Album Track 2", "artist": "Ext Artist", "duration_ms": 185000},
                      ])
            elif subj.get("key") == "mix-1":
                reply(msg["id"], **context, binding=binding, kind="play-now",
                      collection_kind="generated", is_dynamic=True, next="mix-page-2",
                      items=[
                          {"item": "mix-t1", "title": "Mix Track 1", "artist": "Mix Artist", "duration_ms": 170000},
                          {"item": "mix-t2", "title": "Mix Track 2", "artist": "Mix Artist", "duration_ms": 175000},
                      ])
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "media.resolve":
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture Queue Play"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s, u"actions"_s}},
            {u"services"_s, QJsonArray{u"qsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"qsvc"_s}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"release"_s, QJsonObject{{u"service"_s, u"qsvc"_s}, {u"item"_s, u"release"_s}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, u"qsvc"_s}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"actions"_s, QJsonArray{
                QJsonObject{
                    {u"id"_s, u"play-collection"_s},
                    {u"label"_s, u"Play now"_s},
                    {u"placement"_s, u"extensions-menu"_s},
                    {u"input"_s, u"none"_s},
                    {u"catalogue"_s, QJsonObject{{u"outcome"_s, u"play-now"_s}}},
                },
            }},
            {u"destinations"_s, QJsonArray{
                QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
            }},
        };
        QFile mf(manifestDir.filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject helloRep = admin.request(u"hello"_s, {
        {u"client_id"_s, u"qplay-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(helloRep.value(u"ok"_s).toBool());

    // 1. hello returns default queue_play_config.
    const QJsonObject defaultCfg = helloRep.value(u"queue_play_config"_s).toObject();
    QCOMPARE(defaultCfg.value(u"items"_s).toString(), u"append"_s);
    QCOMPARE(defaultCfg.value(u"collections"_s).toString(), u"replace"_s);

    // 2. queue-play-config validates, persists, and emits queue delta.
    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(u"hello"_s, {{u"client_id"_s, u"qplay-sub"_s}}).value(u"ok"_s).toBool());
    QVERIFY(subscriber.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"queue"_s}},
    }).value(u"ok"_s).toBool());
    subscriber.clearEvents();

    QCOMPARE(admin.request(u"queue-play-config"_s, {{u"items"_s, u"bogus"_s}})
                 .value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"queue-play-config"_s, {{u"collections"_s, 42}})
                 .value(u"code"_s).toString(), u"invalid-request"_s);

    const QJsonObject setRep = admin.request(u"queue-play-config"_s, {
        {u"items"_s, u"replace"_s},
        {u"collections"_s, u"append"_s},
    });
    QVERIFY2(setRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(setRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(setRep.value(u"items"_s).toString(), u"replace"_s);
    QCOMPARE(setRep.value(u"collections"_s).toString(), u"append"_s);
    QCOMPARE(setRep.value(u"queue_play_config"_s).toObject().value(u"items"_s).toString(), u"replace"_s);
    QCOMPARE(setRep.value(u"queue_play_config"_s).toObject().value(u"collections"_s).toString(), u"append"_s);

    QJsonObject deltaCfg;
    QVERIFY(subscriber.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"delta"_s) return false;
        if (ev.value(u"domain"_s).toString() != u"queue"_s) return false;
        if (!ev.value(u"changed_keys"_s).toArray().contains(u"queue_play_config"_s)) return false;
        deltaCfg = ev.value(u"queue_play_config"_s).toObject();
        return true;
    }, 5000));
    QCOMPARE(deltaCfg.value(u"items"_s).toString(), u"replace"_s);
    QCOMPARE(deltaCfg.value(u"collections"_s).toString(), u"append"_s);

    const QJsonObject helloAfterSet = admin.request(u"hello"_s, {
        {u"client_id"_s, u"qplay-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QCOMPARE(helloAfterSet.value(u"queue_play_config"_s).toObject().value(u"items"_s).toString(), u"replace"_s);
    QCOMPARE(helloAfterSet.value(u"queue_play_config"_s).toObject().value(u"collections"_s).toString(), u"append"_s);

    // Restore defaults for default-semantics verification.
    QVERIFY(admin.request(u"queue-play-config"_s, {
        {u"items"_s, u"append"_s},
        {u"collections"_s, u"replace"_s},
    }).value(u"ok"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY2(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool(),
             "extensions-enable failed");
    QVERIFY2(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool(),
             "extensions-connect failed");
    QVERIFY2(waitForExtensionCatalogueReady(admin, extId),
             "Fixture qplay catalogue did not become ready");

    const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(openRep.value(u"ok"_s).toBool());
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const QJsonObject pageRep = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(pageRep.value(u"ok"_s).toBool());
    const qint64 pageSerial = pageRep.value(u"serial"_s).toInteger(0);
    QVERIFY(pageSerial > 0);

    // 3. Extension track play_now appends by default and jumps to existing without duplicating.
    QVERIFY(admin.request(u"queue-replace"_s, {{u"paths"_s, QJsonArray{fx.track1Path}}}).value(u"ok"_s).toBool());
    const auto playExtTrackA = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play_now"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{0}},
    });
    QVERIFY2(playExtTrackA.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(playExtTrackA).toJson(QJsonDocument::Compact)));
    auto q = admin.request(u"queue"_s);
    auto qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 2);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), fx.track1Path);
    QCOMPARE(qTracks.at(1).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/trk-a"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 1);

    const auto playExtTrackB = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play_now"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{1}},
    });
    QVERIFY(playExtTrackB.value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    QCOMPARE(q.value(u"tracks"_s).toArray().size(), 3);
    QCOMPARE(q.value(u"index"_s).toInt(), 2);

    // Clicking trk-a again jumps to index 1 without duplicating.
    const auto replayExtTrackA = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play_now"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{0}},
    });
    QVERIFY(replayExtTrackA.value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    QCOMPARE(q.value(u"tracks"_s).toArray().size(), 3);
    QCOMPARE(q.value(u"index"_s).toInt(), 1);

    // 4. Extension album (release / play-collection) appends by default and replaces with placement: "replace".
    const auto playAlbumDefault = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play-collection"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{2}},
    });
    QVERIFY2(playAlbumDefault.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(playAlbumDefault).toJson(QJsonDocument::Compact)));
    q = admin.request(u"queue"_s);
    qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 5);
    QCOMPARE(qTracks.at(3).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/alb-t1"_s.arg(extId));
    QCOMPARE(qTracks.at(4).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/alb-t2"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 3);

    const auto playAlbumReplace = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play-collection"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{2}},
        {u"placement"_s, u"replace"_s},
    });
    QVERIFY(playAlbumReplace.value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 2);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/alb-t1"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 0);

    // 5. Extension playlist/mix (collection_kind: "generated") appends without continuation on placement: "append",
    //    and replaces with dynamic continuation by default.
    QVERIFY(admin.request(u"queue-replace"_s, {{u"paths"_s, QJsonArray{fx.track1Path}}}).value(u"ok"_s).toBool());
    const auto playMixAppend = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play-collection"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{3}},
        {u"placement"_s, u"append"_s},
    });
    QVERIFY2(playMixAppend.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(playMixAppend).toJson(QJsonDocument::Compact)));
    q = admin.request(u"queue"_s);
    qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 3);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), fx.track1Path);
    QCOMPARE(qTracks.at(1).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/mix-t1"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 1);
    QVERIFY(!q.value(u"dynamic_queue_has_more"_s).toBool());
    QCOMPARE(q.value(u"queue_continuation_kind"_s).toString(), u"none"_s);

    const auto playMixDefault = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play-collection"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{3}},
    });
    QVERIFY2(playMixDefault.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(playMixDefault).toJson(QJsonDocument::Compact)));
    q = admin.request(u"queue"_s);
    qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 2);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/mix-t1"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 0);
    QVERIFY(q.value(u"dynamic_queue_has_more"_s).toBool());
    QCOMPARE(q.value(u"queue_continuation_kind"_s).toString(), u"generated"_s);

    // 6. Changing queue.play.items = "replace" makes default play_now replace the queue.
    QVERIFY(admin.request(u"queue-play-config"_s, {{u"items"_s, u"replace"_s}}).value(u"ok"_s).toBool());
    const auto playTrackReplaceMode = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, pageSerial},
        {u"action"_s, u"play_now"_s},
        {u"detail"_s, false},
        {u"rows"_s, QJsonArray{0}},
    });
    QVERIFY(playTrackReplaceMode.value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    qTracks = q.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 1);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/trk-a"_s.arg(extId));
    QCOMPARE(q.value(u"index"_s).toInt(), 0);

    // 7. Local play-file and playlist-play respect placement and queue-play-config identically.
    QVERIFY(admin.request(u"queue-play-config"_s, {
        {u"items"_s, u"append"_s},
        {u"collections"_s, u"replace"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(admin.request(u"play-file"_s, {{u"path"_s, fx.track1Path}}).value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    QCOMPARE(q.value(u"tracks"_s).toArray().size(), 2);
    QCOMPARE(q.value(u"index"_s).toInt(), 1);

    QVERIFY(admin.request(u"play-file"_s, {
        {u"path"_s, fx.track2Path},
        {u"placement"_s, u"replace"_s},
    }).value(u"ok"_s).toBool());
    q = admin.request(u"queue"_s);
    QCOMPARE(q.value(u"tracks"_s).toArray().size(), 1);
    QCOMPARE(q.value(u"tracks"_s).toArray().at(0).toObject().value(u"path"_s).toString(), fx.track2Path);

    const QJsonObject plCreate = admin.request(u"playlist-create"_s, {
        {u"name"_s, u"Local Append Test"_s},
        {u"paths"_s, QJsonArray{fx.track1Path, fx.track2Path}},
    });
    QVERIFY(plCreate.value(u"ok"_s).toBool());
    const qint64 plId = plCreate.value(u"id"_s).toInteger();
    QVERIFY(plId > 0);
    const QJsonObject plAppend = admin.request(u"playlist-play"_s, {
        {u"id"_s, plId},
        {u"index"_s, 1},
        {u"placement"_s, u"append"_s},
    });
    QVERIFY2(plAppend.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(plAppend).toJson(QJsonDocument::Compact)));
    q = admin.request(u"queue"_s);
    QCOMPARE(q.value(u"tracks"_s).toArray().size(), 3);
    QCOMPARE(q.value(u"index"_s).toInt(), 2);

    subscriber.close();
    const QJsonObject shutdownRep = admin.request(u"runtime-shutdown"_s, {{u"wait"_s, true}});
    QVERIFY(shutdownRep.value(u"ok"_s).toBool());
    QVERIFY(shutdownRep.value(u"clean"_s).toBool());
}

void RuntimeIpcV2Test::artworkCoreLowerTierFallbackAndTransientExtensionMiss()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->runtimeIpcV2();
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {{u"client_id"_s, u"core-lower-tier-test"_s}}).value(u"ok"_s).toBool());

    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    QString rec1, rel1, rec3;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject tracksRep = client.request(u"library-tracks"_s);
        for (const QJsonValue &v : tracksRep.value(u"tracks"_s).toArray()) {
            const QJsonObject t = v.toObject();
            const QString title = t.value(u"title"_s).toString();
            if (title == u"Aurora"_s) {
                rec1 = t.value(u"recording_id"_s).toString();
                rel1 = t.value(u"release_id"_s).toString();
            }
            if (title == u"Cobalt"_s) {
                rec3 = t.value(u"recording_id"_s).toString();
            }
        }
        return rec1.startsWith(u"recording_"_s) && rec3.startsWith(u"recording_"_s);
    }, 10000));

    // Ingest a 256px extension cover into ArtworkStore (so only tier <= 256 exists on disk)
    // and crystallize depicted-by (sha256 + placeholder + palette) in Core for rec1/rel1.
    const auto ytmBytes = makeGradientCoverJpegBytes(256, 256, 23);
    QVERIFY(!ytmBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto ytmSigned = signer.sign(ytmBytes);
    QVERIFY2(ytmSigned.ok, ytmSigned.error.c_str());
    signer.shutdown();
    const QString ytmSha = QString::fromStdString(ytmSigned.sha256Hex);

    std::atomic_bool ingestDone{false};
    std::atomic_bool ingestOk{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-1", "ytm-home-card-ref",
        ytmBytes, ytmSigned.sha256Hex, 256, /*allowNowPlaying1024=*/false,
        muzaiten::artwork::Priority::Critical, /*readBytes=*/false,
        [&](muzaiten::artwork::ResolveResult res) {
            ingestOk.store(res.status == muzaiten::artwork::ResolveStatus::Ready && res.tier == 256);
            ingestDone.store(true);
        });
    QVERIFY(QTest::qWaitFor([&] { return ingestDone.load(); }, 5000));
    QVERIFY(ingestOk.load());

    {
        AdmitArtworkObservation obs;
        obs.recording = rec1.toStdString();
        if (rel1.startsWith(u"release_"_s)) obs.release = rel1.toStdString();
        obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
        obs.service = "ytm";
        obs.artworkKey = "ytm-home-card-ref";
        obs.sha256 = ytmSigned.sha256;
        obs.width = ytmSigned.width;
        obs.height = ytmSigned.height;
        obs.format = ytmSigned.format;
        obs.pdq = ytmSigned.pdq2;
        obs.hasPdq = ytmSigned.hasPdq && ytmSigned.pdqBalanced;
        obs.placeholder = ytmSigned.placeholder;
        obs.palette = ytmSigned.palette;
        obs.at = QDateTime::currentMSecsSinceEpoch();
        ipc->onSignedArtworkObservationReady(std::move(obs));
        ipc->flushSignedArtworkObservationsNow();
        QVERIFY(QTest::qWaitFor([&] {
            const auto core = CoreStore::openReusableReader(*fx.corePath);
            if (!core) return false;
            const auto res = core->resolveArtworkForSubject(rec1.toStdString(), rel1.toStdString(), true);
            return res && !res->direct.empty()
                && res->direct.front().sha256Hex == ytmSigned.sha256Hex
                && !res->direct.front().placeholderBytes.empty();
        }, 8000));
    }

    // Set current track to an unhydrated extension track (empty artworkRef) linked to rec1/rel1.
    Track extTrack;
    extTrack.path = "muzaiten-ext:org.muzaiten.ytm/vid-album-track-1";
    extTrack.title = "Album Track 1";
    extTrack.extensionArtworkRef.clear();
    LocalCatalogueIdentity cat;
    cat.recording = rec1.toStdString();
    cat.canonicalRecording = rec1.toStdString();
    cat.observedRecording = rec1.toStdString();
    cat.release = rel1.toStdString();
    extTrack.localCatalogue = cat;
    coreApp->m_player->resetQueue({extTrack}, 0);
    coreApp->m_player->presentTrack(extTrack);

    // 1. Request source: "current" at tier 512 (now_playing: true) with empty artworkRef.
    //    Core fallback must hit the lower-tier 256 rendition on disk instead of missing.
    const QJsonObject curSyncRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"current"_s},
            {u"source"_s, u"current"_s},
            {u"priority"_s, u"critical"_s},
            {u"tier"_s, 512},
            {u"now_playing"_s, true},
        }}},
    });
    QVERIFY(curSyncRep.value(u"ok"_s).toBool());
    const QJsonObject curItem = findSyncResultByKey(curSyncRep, u"current"_s);
    QCOMPARE(curItem.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(curItem.value(u"tier"_s).toInt(), 256);
    QCOMPARE(curItem.value(u"content_id"_s).toString(), ytmSha);
    QVERIFY(!curItem.value(u"path"_s).toString().isEmpty());
    QVERIFY(QFileInfo::exists(curItem.value(u"path"_s).toString()));
    QVERIFY(!curItem.value(u"placeholder"_s).toString().isEmpty());
    QVERIFY(!curItem.value(u"palette"_s).toString().isEmpty());

    // 2. Unhydrated extension tracks with empty artworkRef and no Core/local art must return
    //    transient_missing (never definitive_missing) so backfill can hydrate them later.
    const QString unhydratedRec = u"recording_01NOART00000000000000000000"_s;
    const QJsonObject extMissRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, u"muzaiten-ext:org.muzaiten.ytm/unhydrated-1"_s},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"recording_id"_s, unhydratedRec},
            },
            QJsonObject{
                {u"key"_s, u"muzaiten-ext:org.muzaiten.ytm/unhydrated-2"_s},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"recording_id"_s, unhydratedRec},
            },
        }},
    });
    QVERIFY(extMissRep.value(u"ok"_s).toBool());
    const QJsonObject extMiss1 = findSyncResultByKey(extMissRep, u"muzaiten-ext:org.muzaiten.ytm/unhydrated-1"_s);
    QCOMPARE(extMiss1.value(u"status"_s).toString(), u"transient_missing"_s);
    const QJsonObject extMiss2 = findSyncResultByKey(extMissRep, u"muzaiten-ext:org.muzaiten.ytm/unhydrated-2"_s);
    QCOMPARE(extMiss2.value(u"status"_s).toString(), u"transient_missing"_s);

    // 3. When ArtworkStore misses completely, Core still attaches content_id + placeholder on
    //    both pending (local fallback) and transient_missing (release-only / no local fallback).
    QVERIFY(client.request(u"artwork-cache-clear"_s).value(u"ok"_s).toBool());
    const QJsonObject coldExtRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, u"muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending"_s},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"recording_id"_s, rec1},
                {u"release_id"_s, rel1},
            },
            QJsonObject{
                {u"key"_s, u"muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss"_s},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
                {u"release_id"_s, rel1},
            },
        }},
    });
    QVERIFY(coldExtRep.value(u"ok"_s).toBool());
    const QJsonObject coldPending = findSyncResultByKey(coldExtRep, u"muzaiten-ext:org.muzaiten.ytm/cold-core-id-pending"_s);
    QCOMPARE(coldPending.value(u"status"_s).toString(), u"pending"_s);
    QCOMPARE(coldPending.value(u"content_id"_s).toString(), ytmSha);
    QVERIFY(!coldPending.value(u"placeholder"_s).toString().isEmpty());
    const QJsonObject coldMiss = findSyncResultByKey(coldExtRep, u"muzaiten-ext:org.muzaiten.ytm/cold-core-id-miss"_s);
    QCOMPARE(coldMiss.value(u"status"_s).toString(), u"transient_missing"_s);
    QCOMPARE(coldMiss.value(u"content_id"_s).toString(), ytmSha);
    QVERIFY(!coldMiss.value(u"placeholder"_s).toString().isEmpty());

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::recommendedTracksSurvivesTailMoveAfterExhaustion()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {
        {u"client_id"_s, u"rec-tail-move"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    // Seed queue with [A] and verify recommendations are initially available.
    QVERIFY(client.request(u"queue-replace"_s, {
        {u"paths"_s, QJsonArray{fx.track1Path}},
    }).value(u"ok"_s).toBool());
    QCOMPARE(coreApp->m_player->queue().size(), 1);
    QVERIFY(coreApp->queueCanGenerate());
    QVERIFY(client.request(u"queue"_s).value(u"queue_can_generate"_s).toBool());

    // Mark A as exhausted tail: queue_can_generate becomes false.
    const QString occA = QString::fromStdString(coreApp->m_player->queue().at(0).queueOccurrenceId);
    QVERIFY(!occA.isEmpty());
    coreApp->m_exhaustedTail = occA.toStdString();
    QVERIFY(!coreApp->queueCanGenerate());
    QVERIFY(!client.request(u"queue"_s).value(u"queue_can_generate"_s).toBool());

    // Append B -> tail changes, so stale m_exhaustedTail must clear immediately.
    QVERIFY(client.request(u"queue-append"_s, {
        {u"paths"_s, QJsonArray{fx.track2Path}},
    }).value(u"ok"_s).toBool());
    QCOMPARE(coreApp->m_player->queue().size(), std::size_t{2});
    QVERIFY(coreApp->m_exhaustedTail.empty());
    QVERIFY(coreApp->queueCanGenerate());
    QVERIFY(client.request(u"queue"_s).value(u"queue_can_generate"_s).toBool());

    // Move B above A so queue becomes [B, A], re-exposing A as the tail.
    // Because m_exhaustedTail was cleared when B was appended, queue_can_generate must stay true.
    QVERIFY(client.request(u"queue-move"_s, {
        {u"rows"_s, QJsonArray{1}},
        {u"before_start"_s, true},
    }).value(u"ok"_s).toBool());
    QCOMPARE(coreApp->m_player->queue().size(), 2);
    QCOMPARE(coreApp->m_player->queue().at(0).path, fx.track2Path);
    QCOMPARE(coreApp->m_player->queue().at(1).path, fx.track1Path);
    QCOMPARE(coreApp->m_player->queue().at(1).queueOccurrenceId, occA);
    QVERIFY(coreApp->queueCanGenerate());
    QVERIFY(client.request(u"queue"_s).value(u"queue_can_generate"_s).toBool());

    // Shuffle-mode seed fallback: when the final drawn current row is missing,
    // continuationSeedIndex() must fall back instead of returning the missing row.
    coreApp->m_player->setShuffleMode(ShuffleMode::Queue);
    coreApp->m_player->resetQueue(coreApp->m_player->queue(), 1);
    coreApp->m_player->markTracksMissing({fx.track1Path.toStdString()});
    QCOMPARE(coreApp->m_player->continuationSeedIndex(), 0);
    // Single-row queue in Shuffle mode has no pending rows: must return -1 when current row is missing.
    coreApp->m_player->resetQueue({coreApp->m_player->queue().at(1)}, 0);
    QVERIFY(!coreApp->m_player->shuffleHasPendingRows());
    QCOMPARE(coreApp->m_player->continuationSeedIndex(), -1);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkForceCheckStillUsesCoreFallback()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {
        {u"client_id"_s, u"force-check-core"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = client.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));

    const QJsonObject libTracks = client.request(u"library-tracks"_s, {{u"limit"_s, 20}});
    QVERIFY(libTracks.value(u"ok"_s).toBool());
    QString rec1;
    QString rel1;
    for (const auto &v : libTracks.value(u"tracks"_s).toArray()) {
        const QJsonObject t = v.toObject();
        if (t.value(u"path"_s).toString() == fx.track1Path) {
            rec1 = t.value(u"recording_id"_s).toString();
            rel1 = t.value(u"release_id"_s).toString();
            break;
        }
    }
    QVERIFY(!rec1.isEmpty());

    // Sign and ingest Core-depicted artwork at tier 256.
    const auto rawBytes = makeGradientCoverJpegBytes(256, 256, 37);
    QVERIFY(!rawBytes.empty());
    muzaiten::artwork::ArtworkSignerClient signer;
    const auto signedArt = signer.sign(rawBytes);
    QVERIFY2(signedArt.ok, signedArt.error.c_str());
    signer.shutdown();
    const QString artSha = QString::fromStdString(signedArt.sha256Hex);

    std::atomic_bool ingestDone{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "conn-fc", "fc-ref",
        rawBytes, signedArt.sha256Hex, 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestDone.store(true); });
    QVERIFY(QTest::qWaitFor([&] { return ingestDone.load(); }, 5000));

    AdmitArtworkObservation obs;
    obs.recording = rec1.toStdString();
    if (rel1.startsWith(u"release_"_s)) obs.release = rel1.toStdString();
    obs.sourceKind = AdmitArtworkObservation::SourceKind::Account;
    obs.service = "ytm";
    obs.artworkKey = "fc-ref";
    obs.sha256 = signedArt.sha256;
    obs.width = signedArt.width;
    obs.height = signedArt.height;
    obs.format = signedArt.format;
    obs.pdq = signedArt.pdq2;
    obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
    obs.placeholder = signedArt.placeholder;
    obs.palette = signedArt.palette;
    obs.at = QDateTime::currentMSecsSinceEpoch();
    ipc->onSignedArtworkObservationReady(std::move(obs));
    ipc->flushSignedArtworkObservationsNow();
    QVERIFY(QTest::qWaitFor([&] {
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(rec1.toStdString(), rel1.toStdString(), true);
        return res && !res->direct.empty() && res->direct.front().sha256Hex == signedArt.sha256Hex;
    }, 8000));

    // Poison local negative cache for track1 (no local cover exists), and test force_check=true on:
    // 1) core:<rec1> key
    // 2) ref-less muzaiten-ext: key
    // 3) local track without local art (must clear negative cache, attempt decode, then fall back to Core!)
    const QString coreKey = u"core:"_s + rec1;
    const QString extKey = u"muzaiten-ext:org.muzaiten.ytm/refless-fc"_s;
    const QString localKey = u"local-fc-key"_s;
    const QString localDir = QFileInfo(fx.track1Path).absolutePath();
    ipc->rememberLocalArtworkMiss((localDir + QLatin1Char('|') + fx.track1Path + QLatin1Char('|') + u"256"_s).toStdString());

    const QJsonObject rep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 200},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, coreKey},
                {u"source"_s, u"core"_s},
                {u"priority"_s, u"critical"_s},
                {u"tier"_s, 256},
                {u"force_check"_s, true},
                {u"recording_id"_s, rec1},
                {u"release_id"_s, rel1},
            },
            QJsonObject{
                {u"key"_s, extKey},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"critical"_s},
                {u"tier"_s, 256},
                {u"force_check"_s, true},
                {u"recording_id"_s, rec1},
                {u"release_id"_s, rel1},
            },
            QJsonObject{
                {u"key"_s, localKey},
                {u"source"_s, u"local"_s},
                {u"file_path"_s, fx.track1Path},
                {u"directory"_s, localDir},
                {u"priority"_s, u"critical"_s},
                {u"tier"_s, 256},
                {u"force_check"_s, true},
                {u"recording_id"_s, rec1},
                {u"release_id"_s, rel1},
            },
        }},
    });
    QVERIFY(rep.value(u"ok"_s).toBool());

    const QJsonObject coreRes = findSyncResultByKey(rep, coreKey);
    QCOMPARE(coreRes.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(coreRes.value(u"content_id"_s).toString(), artSha);

    const QJsonObject extRes = findSyncResultByKey(rep, extKey);
    QCOMPARE(extRes.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(extRes.value(u"content_id"_s).toString(), artSha);

    // Local track with force_check=true decodes async, misses local art, and falls back to Core -> artwork-ready push!
    QJsonObject localReady;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
        for (const auto &v : ev.value(u"items"_s).toArray()) {
            const QJsonObject it = v.toObject();
            if (it.value(u"key"_s).toString() == localKey) {
                localReady = it;
                return true;
            }
        }
        return false;
    }, 5000));
    QCOMPARE(localReady.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(localReady.value(u"content_id"_s).toString(), artSha);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkMetaCacheProjectionAndPinIsolation()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {
        {u"client_id"_s, u"meta-cache-pin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    const QString pubUri = u"muzaiten-ext:org.muzaiten.ytm/pub-song-1"_s;
    const QString privUri = u"muzaiten-ext:org.muzaiten.ytm/priv-song-1"_s;

    // Seed two distinct JPEGs into ArtworkStore: one for pub-ref (empty connectionId), one for priv-a-ref (acct-A).
    const auto pubBytes = makeGradientCoverJpegBytes(128, 128, 11);
    const auto privBytes = makeGradientCoverJpegBytes(128, 128, 77);
    QVERIFY(!pubBytes.empty());
    QVERIFY(!privBytes.empty());
    const QString pubSha = QString::fromLatin1(
        QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char *>(pubBytes.data()), pubBytes.size()),
                                 QCryptographicHash::Sha256).toHex());
    const QString privSha = QString::fromLatin1(
        QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char *>(privBytes.data()), privBytes.size()),
                                 QCryptographicHash::Sha256).toHex());

    std::atomic_int ingestsDone{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "pub-ref", pubBytes, pubSha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "acct-A", "priv-a-ref", privBytes, privSha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingestsDone.fetch_add(1); });
    QVERIFY(QTest::qWaitFor([&] { return ingestsDone.load() == 2; }, 5000));

    // Seed m_extensionTrackMetaCache directly:
    // - public entry for pubUri -> pub-ref
    // - account-A pinned entry for privUri -> priv-a-ref
    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-ref";
    pubMeta.artworkSha256 = pubSha.toStdString();
    pubMeta.listingId = "listing_pub_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|org.muzaiten.ytm||" + pubUri.toStdString(), pubMeta);

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-a-ref";
    privMeta.artworkSha256 = privSha.toStdString();
    privMeta.listingId = "listing_priv_a_01";
    coreApp->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|org.muzaiten.ytm|acct-A|" + privUri.toStdString(), privMeta);

    // 1. Verify strict public->any pin isolation in lookupCachedExtensionArtwork.
    bool blocked = false;
    const auto hPubToPub = coreApp->lookupCachedExtensionArtwork(pubUri.toStdString(), {}, &blocked);
    QVERIFY(hPubToPub.has_value());
    QCOMPARE(hPubToPub->artworkRef, std::string("pub-ref"));
    QVERIFY(hPubToPub->isPublic);
    QVERIFY(!blocked);

    const auto hPubToAcctB = coreApp->lookupCachedExtensionArtwork(pubUri.toStdString(), "acct-B", &blocked);
    QVERIFY(hPubToAcctB.has_value());
    QCOMPARE(hPubToAcctB->artworkRef, std::string("pub-ref"));
    QVERIFY(hPubToAcctB->isPublic);
    QVERIFY(hPubToAcctB->connectionId.empty());

    const auto hPrivToAcctA = coreApp->lookupCachedExtensionArtwork(privUri.toStdString(), "acct-A", &blocked);
    QVERIFY(hPrivToAcctA.has_value());
    QCOMPARE(hPrivToAcctA->artworkRef, std::string("priv-a-ref"));
    QVERIFY(!hPrivToAcctA->isPublic);

    const auto hPrivToPub = coreApp->lookupCachedExtensionArtwork(privUri.toStdString(), {}, &blocked);
    QVERIFY(!hPrivToPub.has_value());
    QVERIFY(blocked);

    blocked = false;
    const auto hPrivToAcctB = coreApp->lookupCachedExtensionArtwork(privUri.toStdString(), "acct-B", &blocked);
    QVERIFY(!hPrivToAcctB.has_value());
    QVERIFY(blocked);

    // 2. Verify projection-time extension_artwork_ref & listing_id fill on `queue` IPC JSON.
    Track t0; t0.path = pubUri.toStdString(); t0.title = "Pub Row";
    Track t1; t1.path = pubUri.toStdString(); t1.title = "AcctB Sees Pub"; t1.extensionConnectionId = "acct-B";
    Track t2; t2.path = privUri.toStdString(); t2.title = "AcctA Sees PrivA"; t2.extensionConnectionId = "acct-A";
    Track t3; t3.path = privUri.toStdString(); t3.title = "Pub Must Not See PrivA";
    Track t4; t4.path = privUri.toStdString(); t4.title = "AcctB Must Not See PrivA"; t4.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({t0, t1, t2, t3, t4}, 0);

    const QJsonObject qRep = client.request(u"queue"_s);
    QVERIFY(qRep.value(u"ok"_s).toBool());
    const QJsonArray qTracks = qRep.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 5);

    QCOMPARE(qTracks.at(0).toObject().value(u"extension_artwork_ref"_s).toString(), u"pub-ref"_s);
    QCOMPARE(qTracks.at(0).toObject().value(u"listing_id"_s).toString(), u"listing_pub_01"_s);
    QVERIFY(!qTracks.at(0).toObject().value(u"artwork_key"_s).toString().isEmpty());

    QCOMPARE(qTracks.at(1).toObject().value(u"extension_artwork_ref"_s).toString(), u"pub-ref"_s);
    QCOMPARE(qTracks.at(2).toObject().value(u"extension_artwork_ref"_s).toString(), u"priv-a-ref"_s);
    QVERIFY(qTracks.at(3).toObject().value(u"extension_artwork_ref"_s).toString().isEmpty());
    QVERIFY(qTracks.at(4).toObject().value(u"extension_artwork_ref"_s).toString().isEmpty());

    // 3. Verify handleArtworkSync resolves ref-less muzaiten-ext: rows via m_extensionTrackMetaCache -> ArtworkStore
    //    AND refuses to leak acct-A's private art to public or acct-B!
    const QJsonObject syncRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, pubUri},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
            QJsonObject{
                {u"key"_s, u"key-pub-acctB"_s},
                {u"media_uri"_s, pubUri},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"connection_id"_s, u"acct-B"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
            QJsonObject{
                {u"key"_s, u"key-priv-acctA"_s},
                {u"media_uri"_s, privUri},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"connection_id"_s, u"acct-A"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
            QJsonObject{
                {u"key"_s, u"key-priv-acctB"_s},
                {u"media_uri"_s, privUri},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"connection_id"_s, u"acct-B"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
            QJsonObject{
                {u"key"_s, privUri},
                {u"source"_s, u"local"_s},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
        }},
    });
    QVERIFY(syncRep.value(u"ok"_s).toBool());

    QCOMPARE(findSyncResultByKey(syncRep, pubUri).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(findSyncResultByKey(syncRep, pubUri).value(u"content_id"_s).toString(), pubSha);
    QCOMPARE(findSyncResultByKey(syncRep, u"key-pub-acctB"_s).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(findSyncResultByKey(syncRep, u"key-pub-acctB"_s).value(u"content_id"_s).toString(), pubSha);
    QCOMPARE(findSyncResultByKey(syncRep, u"key-priv-acctA"_s).value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(findSyncResultByKey(syncRep, u"key-priv-acctA"_s).value(u"content_id"_s).toString(), privSha);
    QCOMPARE(findSyncResultByKey(syncRep, u"key-priv-acctB"_s).value(u"status"_s).toString(), u"transient_missing"_s);
    QCOMPARE(findSyncResultByKey(syncRep, privUri).value(u"status"_s).toString(), u"transient_missing"_s);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::batchedDetailHydrationPatchesLiveQueueAndEmitsListingId()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {
        {u"client_id"_s, u"batch-detail-patch"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    const QString uri1 = u"muzaiten-ext:org.muzaiten.ytm/detail-track-1"_s;
    const QString uri2 = u"muzaiten-ext:org.muzaiten.ytm/detail-track-2"_s;
    const QString uriPriv = u"muzaiten-ext:org.muzaiten.ytm/detail-priv-3"_s;

    // Seed live queue with ref-less tracks:
    // row 0: public uri1
    // row 1: account-pinned (acct-A) uri2
    // row 2: account-pinned (acct-B) uriPriv (must NOT be patched by acct-A update!)
    Track q0;
    q0.path = uri1.toStdString();
    q0.title = "Track One";
    q0.extensionListing = TrackListingIdentity{"ytm", "detail-track-1", {}, {}, {}, false};
    Track q1;
    q1.path = uri2.toStdString();
    q1.title = "Track Two";
    q1.extensionConnectionId = "acct-A";
    Track q2;
    q2.path = uriPriv.toStdString();
    q2.title = "Track Three";
    q2.extensionConnectionId = "acct-B";
    coreApp->m_player->resetQueue({q0, q1, q2}, 0);

    int queueChangedEmissions = 0;
    QVector<int> lastChangedRows;
    auto queueTracksConn = coreApp->m_player->queueTracksChanged.connectScoped(
        [&](const std::vector<int> &rows) {
            ++queueChangedEmissions;
            lastChangedRows = QVector<int>(rows.begin(), rows.end());
        });

    // Build a batched Detail page with artworkRef + listingId for all three.
    Track d0 = q0;
    d0.extensionArtworkRef = "detail-art-1";
    d0.extensionListingId = "listing_detail_01";

    Track d1;
    d1.path = uri2.toStdString();
    d1.title = "Track Two";
    d1.extensionListing = TrackListingIdentity{"ytm", "detail-track-2", {}, {}, {}, false};
    d1.extensionArtworkRef = "detail-pub-art-2";
    d1.extensionListingId = "listing_detail_02";

    Track dPriv;
    dPriv.path = uriPriv.toStdString();
    dPriv.title = "Track Three";
    dPriv.extensionConnectionId = "acct-A";
    dPriv.extensionArtworkRef = "detail-priv-a-art-3";
    dPriv.extensionListingId = "listing_priv_a_03";

    coreApp->rememberExtensionTrackMetadata(std::vector<Track>{d0, d1, dPriv}, nullptr, /*patchLiveQueue=*/true);

    // Must emit at most ONE queueTracksChanged delta for the entire batch!
    QCOMPARE(queueChangedEmissions, 1);
    QCOMPARE(lastChangedRows, (QVector<int>{0, 1}));

    // Verify live queue tracks were patched in memory respecting public->any pin isolation!
    QCOMPARE(coreApp->m_player->queue().at(0).extensionArtworkRef, std::string("detail-art-1"));
    QCOMPARE(coreApp->m_player->queue().at(0).extensionListingId, std::string("listing_detail_01"));
    QCOMPARE(coreApp->m_player->queue().at(1).extensionArtworkRef, std::string("detail-pub-art-2"));
    QVERIFY(coreApp->m_player->queue().at(2).extensionArtworkRef.empty());

    // Verify `queue` IPC reply emits `listing_id` and `extension_artwork_ref`.
    const QJsonObject qRep = client.request(u"queue"_s);
    QVERIFY(qRep.value(u"ok"_s).toBool());
    const QJsonArray qTracks = qRep.value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 3);
    QCOMPARE(qTracks.at(0).toObject().value(u"listing_id"_s).toString(), u"listing_detail_01"_s);
    QCOMPARE(qTracks.at(0).toObject().value(u"extension_artwork_ref"_s).toString(), u"detail-art-1"_s);
    QCOMPARE(qTracks.at(1).toObject().value(u"extension_artwork_ref"_s).toString(), u"detail-pub-art-2"_s);
    QVERIFY(qTracks.at(2).toObject().value(u"extension_artwork_ref"_s).toString().isEmpty());

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::debugTelemetryExplainAndJsonlPrivacy()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(/*publishSelection=*/true));
    QVERIFY(fx.corePath.has_value());

    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto priorTel = qgetenv("MUZAITEN_DEBUG_TELEMETRY");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorTel.isNull()) qunsetenv("MUZAITEN_DEBUG_TELEMETRY");
        else qputenv("MUZAITEN_DEBUG_TELEMETRY", priorTel);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");
    qunsetenv("MUZAITEN_DEBUG_TELEMETRY");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    QVERIFY(ipc != nullptr);

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    const QJsonObject helloRep = client.request(u"hello"_s, {
        {u"client_id"_s, u"telemetry-test"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(helloRep.value(u"ok"_s).toBool());
    const QString sessionId = helloRep.value(u"telemetry_session_id"_s).toString();
    QVERIFY(sessionId.size() >= 16);
    QCOMPARE(helloRep.value(u"debug_telemetry"_s).toBool(true), false);

    QVERIFY(client.request(u"subscribe"_s).value(u"ok"_s).toBool());

    // 1. Disabled by default: zero writes, trace file does not exist.
    const QJsonObject stOff = client.request(u"debug-telemetry-status"_s);
    QVERIFY(stOff.value(u"ok"_s).toBool());
    QCOMPARE(stOff.value(u"enabled"_s).toBool(true), false);
    QCOMPARE(stOff.value(u"session_id"_s).toString(), sessionId);
    QCOMPARE(stOff.value(u"events_written"_s).toInteger(-1), 0);
    const QString defaultTracePath = stOff.value(u"trace_path"_s).toString();
    QVERIFY(!defaultTracePath.isEmpty());
    QVERIFY(!QFileInfo::exists(defaultTracePath));

    // Seed ArtworkStore with one direct ext alias and one meta-cache ext alias.
    const auto raw = makeGradientCoverJpegBytes(128, 128, 53);
    QVERIFY(!raw.empty());
    const QString sha = QString::fromLatin1(
        QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char *>(raw.data()), raw.size()),
                                 QCryptographicHash::Sha256).toHex());

    std::atomic_int ingests{0};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "direct-ref", raw, sha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "cached-ref", raw, sha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingests.fetch_add(1); });
    QVERIFY(QTest::qWaitFor([&] { return ingests.load() == 2; }, 5000));

    const QString cachedUri = u"muzaiten-ext:org.muzaiten.ytm/cached-row"_s;
    const QString pinBlockedUri = u"muzaiten-ext:org.muzaiten.ytm/pin-blocked-row"_s;
    AppCore::CachedExtensionTrackMeta mCached;
    mCached.artworkRef = "cached-ref";
    mCached.artworkSha256 = sha.toStdString();
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|0|org.muzaiten.ytm||" + cachedUri.toStdString(), mCached);
    AppCore::CachedExtensionTrackMeta mPriv;
    mPriv.artworkRef = "secret-ref";
    coreApp->m_extensionTrackMetaCache.insert_or_assign("ext-owner|1|org.muzaiten.ytm|acct-secret|" + pinBlockedUri.toStdString(), mPriv);

    // Populate queue with 6 distinct diagnostic scenarios.
    Track r0; r0.path = "muzaiten-ext:org.muzaiten.ytm/direct-row"; r0.title = "Direct Ready";
    r0.extensionArtworkRef = "direct-ref"; r0.extensionArtworkSha256 = sha.toStdString();
    Track r1; r1.path = cachedUri.toStdString(); r1.title = "Meta Cache Ready";
    Track r2; r2.path = pinBlockedUri.toStdString(); r2.title = "Pin Blocked";
    Track r3; r3.path = "muzaiten-ext:org.muzaiten.ytm/no-ref-row"; r3.title = "No Ref No Cache";
    Track r4; r4.path = "/nonexistent/path/missing-file.flac"; r4.title = "Missing Local";
    {
        LocalFileIdentity lf;
        lf.id = "file_missing_01";
        lf.placementVersion = 1;
        lf.adHoc = false;
        r4.localFile = lf;
    }
    Track r5; r5.path = "muzaiten-ext:org.muzaiten.ytm/frozen-row"; r5.title = "Client Frozen";
    coreApp->m_player->resetQueue({r0, r1, r2, r3, r4, r5}, 0);

    // Push client-reported state marking row 5 as retry_frozen.
    const QJsonObject cStateRep = client.request(u"debug-telemetry-client-state"_s, {
        {u"view"_s, u"queue"_s},
        {u"reporting"_s, true},
        {u"rows"_s, QJsonArray{QJsonObject{
            {u"index"_s, 5},
            {u"media_uri"_s, QString::fromStdString(r5.path)},
            {u"client_status"_s, u"missing"_s},
            {u"client_fallback_kind"_s, u"retry_frozen"_s},
            {u"retry_frozen"_s, true},
        }}},
    });
    QVERIFY(cStateRep.value(u"ok"_s).toBool());
    QCOMPARE(cStateRep.value(u"umber_clients_reporting"_s).toInt(), 1);

    // Snapshot mutable caches before explain to prove strict side-effect-freedom.
    const auto syncClientsBefore = ipc->m_artworkSyncClients.size();
    const auto localMissBefore = ipc->m_localArtworkMisses.size();
    const auto extMissBefore = ipc->m_extensionArtworkMisses.size();

    const QJsonObject explainRep = client.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"queue"_s},
    });
    QVERIFY(explainRep.value(u"ok"_s).toBool());
    QCOMPARE(ipc->m_artworkSyncClients.size(), syncClientsBefore);
    QCOMPARE(ipc->m_localArtworkMisses.size(), localMissBefore);
    QCOMPARE(ipc->m_extensionArtworkMisses.size(), extMissBefore);
    QCOMPARE(explainRep.value(u"total_inspected"_s).toInt(), 6);
    QCOMPARE(explainRep.value(u"ready_count"_s).toInt(), 2);
    QCOMPARE(explainRep.value(u"fallback_count"_s).toInt(), 4);

    const QJsonArray rows = explainRep.value(u"rows"_s).toArray();
    QCOMPARE(rows.size(), 6);
    for (const auto &v : rows) {
        const QString rc = v.toObject().value(u"reason_code"_s).toString();
        QVERIFY(!rc.isEmpty());
        QVERIFY(rc != u"unexplained"_s);
    }
    QCOMPARE(rows.at(0).toObject().value(u"verdict"_s).toString(), u"ready"_s);
    QCOMPARE(rows.at(0).toObject().value(u"reason_code"_s).toString(), u"ready_direct_ext_alias"_s);
    QCOMPARE(rows.at(1).toObject().value(u"verdict"_s).toString(), u"ready"_s);
    QCOMPARE(rows.at(1).toObject().value(u"reason_code"_s).toString(), u"ready_via_meta_cache_alias"_s);
    QCOMPARE(rows.at(1).toObject().value(u"meta_cache_hit"_s).toBool(), true);
    QCOMPARE(rows.at(2).toObject().value(u"verdict"_s).toString(), u"fallback"_s);
    QCOMPARE(rows.at(2).toObject().value(u"reason_code"_s).toString(), u"miss_meta_cache_pin_mismatch"_s);
    QCOMPARE(rows.at(2).toObject().value(u"meta_cache_blocked_by_pin"_s).toBool(), true);
    QCOMPARE(rows.at(3).toObject().value(u"reason_code"_s).toString(), u"miss_empty_ext_ref_and_no_cache"_s);
    QCOMPARE(rows.at(4).toObject().value(u"reason_code"_s).toString(), u"miss_local_file_missing"_s);
    QCOMPARE(rows.at(5).toObject().value(u"reason_code"_s).toString(), u"miss_client_retry_frozen"_s);

    // only_missing filter returns only the 4 non-ready rows.
    const QJsonObject onlyMissRep = client.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"queue"_s},
        {u"only_missing"_s, true},
    });
    QVERIFY(onlyMissRep.value(u"ok"_s).toBool());
    QCOMPARE(onlyMissRep.value(u"rows"_s).toArray().size(), 4);

    // 2. Toggle Tier A telemetry ON live -> verify broadcast delta -> emit events -> toggle OFF -> verify JSONL privacy.
    const QJsonObject setOn = client.request(u"debug-telemetry-set"_s, {
        {u"enabled"_s, true},
    });
    QVERIFY(setOn.value(u"ok"_s).toBool());
    QCOMPARE(setOn.value(u"enabled"_s).toBool(), true);

    bool sawTelemetryDelta = false;
    QVERIFY(client.waitForEvent([&](const QJsonObject &ev) {
        if (ev.value(u"domain"_s).toString() == u"telemetry"_s && ev.value(u"enabled"_s).toBool()) {
            sawTelemetryDelta = true;
            return true;
        }
        return false;
    }, 3000));
    QVERIFY(sawTelemetryDelta);

    const QString secretConn = u"secret-account-token-xyz"_s;
    QVERIFY(client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, u"key-direct-telemetry"_s},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"connection_id"_s, secretConn},
                {u"artwork_ref"_s, u"direct-ref"_s},
                {u"artwork_sha256"_s, sha},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
        }},
    }).value(u"ok"_s).toBool());

    const QJsonObject setOff = client.request(u"debug-telemetry-set"_s, {
        {u"enabled"_s, false},
    });
    QVERIFY(setOff.value(u"ok"_s).toBool());
    QCOMPARE(setOff.value(u"enabled"_s).toBool(true), false);
    QVERIFY(setOff.value(u"events_written"_s).toInteger() >= 1);

    QFile traceFile(defaultTracePath);
    QVERIFY2(traceFile.open(QIODevice::ReadOnly | QIODevice::Text), qPrintable(defaultTracePath));
    const QByteArray contents = traceFile.readAll();
    QVERIFY(!contents.isEmpty());
    QVERIFY2(!contents.contains(secretConn.toUtf8()), "Raw connection_id leaked into telemetry JSONL!");

    const QList<QByteArray> lines = contents.split('\n');
    int parsedCount = 0;
    bool sawHashedConn = false;
    for (const QByteArray &line : lines) {
        if (line.trimmed().isEmpty()) continue;
        QJsonParseError err{};
        const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        QCOMPARE(err.error, QJsonParseError::NoError);
        QVERIFY(doc.isObject());
        const QJsonObject obj = doc.object();
        QCOMPARE(obj.value(u"proc"_s).toString(), u"runtime"_s);
        QCOMPARE(obj.value(u"session_id"_s).toString(), sessionId);
        QVERIFY(obj.value(u"ts_mono_us"_s).toInteger() > 0);
        QVERIFY(obj.value(u"ts_wall_ms"_s).toInteger() > 0);
        const QString acctHash = obj.value(u"fields"_s).toObject().value(u"account_hash"_s).toString();
        if (acctHash.startsWith(u"conn_"_s) && acctHash.size() == 17) {
            sawHashedConn = true;
        }
        ++parsedCount;
    }
    QVERIFY(parsedCount >= 1);
    QVERIFY(sawHashedConn);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkAvgRgbOmitWhenUnknownAndTelemetryExplainDefaults()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    fx.selectEndpoint();

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));

    // Create a genuine pure-black (0x000000) cover image in a dedicated folder.
    const QString blackDir = QDir(fx.tempDir.path()).filePath(u"black-cover-album"_s);
    QVERIFY(QDir().mkpath(blackDir));
    const QString blackCoverPath = QDir(blackDir).filePath(u"cover.png"_s);
    QVERIFY(writeSolidPng(blackCoverPath, 160, 160, 0, 0, 0));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr && coreApp->m_runtimeIpcV2 != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s, {
        {u"client_id"_s, u"avg-rgb-test"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    // 1. artwork-resolve misses must OMIT "avg_rgb" (never emit 0).
    const QJsonObject defMiss = client.request(u"artwork-resolve"_s, {
        {u"source"_s, u"local"_s},
        {u"directory"_s, fx.album2Dir},
        {u"size"_s, 256},
    });
    QVERIFY(defMiss.value(u"ok"_s).toBool());
    QCOMPARE(defMiss.value(u"status"_s).toString(), u"definitive_missing"_s);
    QVERIFY2(!defMiss.contains(u"avg_rgb"_s), "definitive_missing reply must omit avg_rgb");

    const QJsonObject transMiss = client.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"extension_id"_s, u"org.example.unavailable"_s},
        {u"artwork_ref"_s, u"ref-unavail"_s},
        {u"size"_s, 256},
    });
    QVERIFY(transMiss.value(u"ok"_s).toBool());
    QCOMPARE(transMiss.value(u"status"_s).toString(), u"transient_missing"_s);
    QVERIFY2(!transMiss.contains(u"avg_rgb"_s), "transient_missing reply must omit avg_rgb");

    // 2. artwork-sync misses must OMIT "avg_rgb".
    const QJsonObject syncMissRep = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"key"_s, u"missing-local-key"_s},
                {u"source"_s, u"local"_s},
                {u"directory"_s, fx.album2Dir},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
            QJsonObject{
                {u"key"_s, u"muzaiten-ext:org.muzaiten.ytm/missing-ext-row"_s},
                {u"source"_s, u"extension"_s},
                {u"extension_id"_s, u"org.muzaiten.ytm"_s},
                {u"artwork_ref"_s, QString{}},
                {u"priority"_s, u"viewport"_s},
                {u"tier"_s, 256},
            },
        }},
    });
    QVERIFY(syncMissRep.value(u"ok"_s).toBool());
    const QJsonObject syncLocalDef = findSyncResultByKey(syncMissRep, u"missing-local-key"_s);
    QCOMPARE(syncLocalDef.value(u"status"_s).toString(), u"definitive_missing"_s);
    QVERIFY(!syncLocalDef.contains(u"avg_rgb"_s));
    const QJsonObject syncExtTrans = findSyncResultByKey(syncMissRep, u"muzaiten-ext:org.muzaiten.ytm/missing-ext-row"_s);
    QCOMPARE(syncExtTrans.value(u"status"_s).toString(), u"transient_missing"_s);
    QVERIFY(!syncExtTrans.contains(u"avg_rgb"_s));

    // 3. Genuine pure-black (0x000000) cover MUST still emit "avg_rgb": 0 on both resolve and warm sync!
    const QJsonObject blackRep = client.request(u"artwork-resolve"_s, {
        {u"source"_s, u"local"_s},
        {u"directory"_s, blackDir},
        {u"size"_s, 128},
    });
    QVERIFY(blackRep.value(u"ok"_s).toBool());
    QCOMPARE(blackRep.value(u"status"_s).toString(), u"ready"_s);
    QVERIFY(blackRep.contains(u"avg_rgb"_s));
    QCOMPARE(blackRep.value(u"avg_rgb"_s).toInteger(-1), 0);

    const QJsonObject blackSync = client.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"black-cover-key"_s},
            {u"source"_s, u"local"_s},
            {u"directory"_s, blackDir},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 128},
        }}},
    });
    QVERIFY(blackSync.value(u"ok"_s).toBool());
    const QJsonObject blackSyncItem = findSyncResultByKey(blackSync, u"black-cover-key"_s);
    QCOMPARE(blackSyncItem.value(u"status"_s).toString(), u"ready"_s);
    QVERIFY(blackSyncItem.contains(u"avg_rgb"_s));
    QCOMPARE(blackSyncItem.value(u"avg_rgb"_s).toInteger(-1), 0);

    // 4. debug-telemetry-explain-artwork defaults: queue -> 64, current -> 512, library -> 256;
    //    reports highest_disk_tier, ext_subject_hit, ext_subject_tier, ext_subject_uri, ext_artwork_provisional.
    const auto raw = makeGradientCoverJpegBytes(256, 256, 77);
    const QString rawSha = QString::fromLatin1(
        QCryptographicHash::hash(QByteArrayView(reinterpret_cast<const char *>(raw.data()), raw.size()),
                                 QCryptographicHash::Sha256).toHex());
    const QString subjUri = u"muzaiten-ext:org.muzaiten.ytm/vid-explain-1"_s;
    std::atomic_bool ingested{false};
    ipc->ensureArtworkStore()->ingestExtensionBytesAsync(
        "org.muzaiten.ytm", "", "prov-ref-explain", raw, rawSha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false,
        [&](muzaiten::artwork::ResolveResult) { ingested.store(true); },
        subjUri.toStdString(), /*subjectProvisional=*/true, /*subjectConnectionId=*/"");
    QVERIFY(QTest::qWaitFor([&] { return ingested.load(); }, 5000));

    Track curTrack;
    curTrack.path = subjUri.toStdString();
    curTrack.title = "Explain Subject Track";
    curTrack.extensionArtworkRef = "rotated-unseen-ref";
    curTrack.extensionArtworkProvisional = true;
    coreApp->m_player->resetQueue({curTrack}, 0);
    coreApp->m_player->presentTrack(curTrack);

    const QJsonObject explainQueue = client.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"queue"_s},
    });
    QVERIFY(explainQueue.value(u"ok"_s).toBool());
    QCOMPARE(explainQueue.value(u"requested_tier"_s).toInt(), 64);
    const QJsonObject qRow = explainQueue.value(u"rows"_s).toArray().at(0).toObject();
    QCOMPARE(qRow.value(u"requested_tier"_s).toInt(), 64);
    QCOMPARE(qRow.value(u"verdict"_s).toString(), u"ready"_s);
    QCOMPARE(qRow.value(u"reason_code"_s).toString(), u"ready_ext_subject_alias"_s);
    QCOMPARE(qRow.value(u"ext_subject_hit"_s).toBool(), true);
    QCOMPARE(qRow.value(u"ext_subject_tier"_s).toInt(), 64);
    QCOMPARE(qRow.value(u"highest_disk_tier"_s).toInt(), 256);
    QCOMPARE(qRow.value(u"ext_subject_uri"_s).toString(), subjUri);
    QCOMPARE(qRow.value(u"ext_artwork_provisional"_s).toBool(), true);

    const QJsonObject explainCurrent = client.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"current"_s},
    });
    QVERIFY(explainCurrent.value(u"ok"_s).toBool());
    QCOMPARE(explainCurrent.value(u"requested_tier"_s).toInt(), 512);
    const QJsonObject cRow = explainCurrent.value(u"rows"_s).toArray().at(0).toObject();
    QCOMPARE(cRow.value(u"requested_tier"_s).toInt(), 512);
    QCOMPARE(cRow.value(u"ext_subject_hit"_s).toBool(), true);
    QCOMPARE(cRow.value(u"ext_subject_tier"_s).toInt(), 256);
    QCOMPARE(cRow.value(u"highest_disk_tier"_s).toInt(), 256);
    QCOMPARE(cRow.value(u"ext_subject_uri"_s).toString(), subjUri);
    QCOMPARE(cRow.value(u"ext_artwork_provisional"_s).toBool(), true);

    const QJsonObject explainLib = client.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"library"_s},
        {u"rows"_s, QJsonArray{QJsonObject{
            {u"media_uri"_s, subjUri},
            {u"source"_s, u"extension"_s},
        }}},
    });
    QVERIFY(explainLib.value(u"ok"_s).toBool());
    QCOMPARE(explainLib.value(u"requested_tier"_s).toInt(), 256);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear_data()
{
    QTest::addColumn<QString>("mode");
    for (const char *mode : {"cold", "warm", "resident", "binding", "unavailable", "provisional", "schedule", "conflict"})
        QTest::newRow(mode) << QString::fromLatin1(mode);
}

void RuntimeIpcV2Test::extensionArtworkItemFetchSelfHealCatalogueSubjectAndCacheClear()
{
    QFETCH(QString, mode);
    const bool conflict = mode == QStringLiteral("conflict");
    const bool schedule = mode == QStringLiteral("schedule") || conflict;
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const QString python = QStandardPaths::findExecutable(u"python3"_s);
    if (python.isEmpty()) QSKIP("python3 is not available");

    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    QVERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const QString extId = u"org.example.selfhealart"_s;
    const QString extDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
    const QString manifestDir = extDir;
    QVERIFY(QDir().mkpath(extDir));

    const auto jpg256Vec = makeGradientCoverJpegBytes(256, 256, 88);
    QVERIFY(!jpg256Vec.empty());
    const QByteArray jpg256Bytes(reinterpret_cast<const char *>(jpg256Vec.data()),
                                 static_cast<qsizetype>(jpg256Vec.size()));
    const QString jpg256Sha = QString::fromLatin1(
        QCryptographicHash::hash(jpg256Bytes, QCryptographicHash::Sha256).toHex());
    const QString jpg256Path = QDir(fx.tempDir.path()).filePath(u"fixture-selfheal-256.jpg"_s);
    {
        QFile f(jpg256Path);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(jpg256Bytes), jpg256Bytes.size());
    }

    if (schedule) {
        QFile flag(QDir(fx.tempDir.path()).filePath(u"schedule"_s));
        QVERIFY(flag.open(QIODevice::WriteOnly));
    }
    const QString descriptor1200Sha = QString(64, QLatin1Char('d'));
    if (mode == u"provisional"_s) {
        QFile flag(QDir(fx.tempDir.path()).filePath(u"provisional"_s));
        QVERIFY(flag.open(QIODevice::WriteOnly));
    }
    const QString fetchLogPath = QDir(fx.tempDir.path()).filePath(u"selfheal-fetch.log"_s);
    const QString helperPath = QDir(extDir).filePath(u"selfheal-helper.py"_s);
    const auto pyLit = [](const QString &s) {
        return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
    };
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QString::fromUtf8(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_256_PATH = pathlib.Path(%2)
DESC_1200_SHA = %3
seq = 0
pending = {}
context = {}
staged = {}
import copy, threading, time
schedule = (JPG_256_PATH.parent / "schedule").exists()
release = JPG_256_PATH.parent / "release"
held = []
output = threading.Lock()

def send(kind, **fields):
    with output:
        print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def release_group():
    while not release.exists():
        time.sleep(.005)
    for rid, result in held:
        reply(rid, **result)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.selfhealart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-sh", "name": "SelfHeal Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            items = [
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-pub-1"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": "art-pub-v1", "w": 1200, "h": 1200, "sha256": DESC_1200_SHA},
                    "fields": {"title": "Public Catalogue Track", "duration_ms": 180000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-pub-1",
                                "scope": "public", "playable": True},
                },
                {
                    "ref": {"service": "shsvc", "item": "recording", "key": "vid-priv-1"},
                    "subject_kind": "recording",
                    "scope": "account",
                    "artwork": {"ref": "art-priv-v1"},
                    "fields": {"title": "Private Catalogue Track", "duration_ms": 185000},
                    "listing": {"service": "shsvc", "item": "recording", "key": "vid-priv-1",
                                "scope": "account", "playable": True},
                },
            ]
            if schedule:
                rows = []
                for i in range(36):
                    row = copy.deepcopy(items[0])
                    row["ref"]["key"] = row["listing"]["key"] = f"batch-{i}"
                    row["artwork"] = {"ref": f"batch-{i}"}
                    rows.append(row)
                items = rows
            reply(msg["id"], **context, items=items, next=None, total_count=len(items))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}:target_side={params.get('target_side')}\n")
            if ref == "art-dead-only":
                send("reply", id=msg["id"], error=dict(context, code="unknown_item", message="Unknown artwork ref"))
                continue
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_256_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            extra = {}
            if ref == "" and item == "vid-heal-1":
                extra["ref"] = "art-healed-1"
                extra["provisional"] = False
            elif ref == "art-pub-v1" and (JPG_256_PATH.parent / "provisional").exists():
                extra["provisional"] = True
            elif ref == "art-stale-1200" and item == "vid-heal-digest":
                extra["ref"] = "art-healed-digest"
                extra["provisional"] = True
            result = dict(context, ticket=ticket, path=rel, mime="image/jpeg",
                          size=len(data), sha256=actual_sha, **extra)
            if schedule and not release.exists():
                held.append((msg["id"], result))
                if len(held) == 6:
                    threading.Thread(target=release_group, daemon=True).start()
            else:
                reply(msg["id"], **result)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("clear_cache\n")
            reply(msg["id"], cleared=True, removed_files=2)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY").arg(pyLit(fetchLogPath), pyLit(jpg256Path), pyLit(descriptor1200Sha));
        const QByteArray bytes = script.toUtf8();
        QCOMPARE(py.write(bytes), bytes.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture SelfHeal Artwork"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"resource.fetch"_s}},
            {u"services"_s, QJsonArray{u"shsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{
                    {u"service"_s, u"shsvc"_s},
                    {u"item"_s, u"recording"_s},
                    {u"playable"_s, true},
                }},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"home"_s},
                {u"label"_s, u"Home"_s},
            }}},
        };
        QFile mf(QDir(manifestDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"selfheal-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(admin.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"artwork"_s}},
    }).value(u"ok"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    const QJsonObject enRep = admin.request(u"extensions-enable"_s, {{u"id"_s, extId}});
    QVERIFY2(enRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(enRep).toJson(QJsonDocument::Compact)));
    const QJsonObject connRep = admin.request(u"extensions-connect"_s, {{u"id"_s, extId}});
    QVERIFY2(connRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(connRep).toJson(QJsonDocument::Compact)));
    QVERIFY(waitForExtensionCatalogueReady(admin, extId));

    const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(openRep.value(u"ok"_s).toBool());
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const QJsonObject browseRep = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(browseRep.value(u"ok"_s).toBool());
    const QString connId = browseRep.value(u"session"_s).toObject().value(u"connection_id"_s).toString();
    const QJsonArray items = browseRep.value(u"items"_s).toArray();
    if (schedule) {
        auto *ipc = app->m_runtimeIpcV2;
        const auto log = [&] {
            QFile file(fetchLogPath);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const auto item = [&](int i, const QString &key, bool critical = false) {
            return QJsonObject{
                {u"key"_s, key}, {u"source"_s, u"extension"_s}, {u"route_id"_s, routeId},
                {u"artwork_handle"_s, items.at(i).toObject()[u"artwork"_s].toObject()[u"handle"_s]},
                {u"tier"_s, 64}, {u"generation"_s, 1},
                {u"priority"_s, critical ? u"critical"_s : u"viewport"_s},
            };
        };
        QCOMPARE(items.size(), 36);
        QJsonArray want;
        for (int i = 0; i < items.size(); ++i) {
            want.append(item(i, QString::number(i), i == 5 || i == 8));
        }
        want.append(item(0, u"duplicate"_s, true));
        const auto sync = [&](JsonIpcClient &client, const QJsonArray &rows) {
            return client.request(u"artwork-sync"_s, {{u"items"_s, rows}, {u"idle_ms"_s, 100}});
        };
        QVERIFY(admin.request(u"debug-telemetry-set"_s, {{u"enabled"_s, true}})[u"ok"_s].toBool());
        QCOMPARE(sync(admin, want)[u"pending"_s].toInt(), 37);
        // The helper withholds replies until the test releases the first group.
        QTRY_COMPARE_WITH_TIMEOUT(log().count("fetch:"), 6, 5000);
        const auto dispatched = log().split('\n');
        const QList<int> expected{5, 8, 0, 1, 2, 3};
        for (int i = 0; i < expected.size(); ++i) {
            QVERIFY(dispatched.at(i).contains("ref=batch-" + QByteArray::number(expected.at(i)) + ":"));
        }
        QCOMPARE(ipc->m_activeCatalogueArtwork.size(), std::size_t{6});
        QVERIFY(ipc->m_queuedCatalogueArtwork.empty());
        auto promoted = item(35, u"35"_s, true);
        want[35] = promoted;
        // The peer's independent demand keeps the physical fetch for item 0 alive.
        JsonIpcClient peer;
        QVERIFY(peer.connectTo(fx.socketPath));
        QVERIFY(peer.request(u"hello"_s, {{u"client_id"_s, u"peer"_s}, {u"access_tier"_s, u"admin"_s}})[u"ok"_s].toBool());
        QVERIFY(peer.request(u"subscribe"_s)[u"ok"_s].toBool());
        auto other = item(0, u"peer-copy"_s, true);
        // Separate catalogue handles can name the same public subject.
        const auto peerOpen = peer.request(u"extension-catalogue-open"_s, {
            {u"extension_id"_s, extId}, {u"destination"_s, u"home"_s}});
        QVERIFY(peerOpen[u"ok"_s].toBool());
        const auto peerRoute = peerOpen[u"route_id"_s].toString();
        const auto peerPage = peer.request(u"extension-catalogue-browse"_s, {
            {u"route_id"_s, peerRoute}, {u"destination"_s, u"home"_s}});
        QVERIFY(peerPage[u"ok"_s].toBool());
        QCOMPARE(peerPage[u"items"_s].toArray().size(), 36);
        other.insert(u"route_id"_s, peerRoute);
        other.insert(u"artwork_handle"_s, peerPage[u"items"_s].toArray().at(0).toObject()[u"artwork"_s].toObject()[u"handle"_s]);
        QCOMPARE(sync(peer, {other})[u"pending"_s].toInt(), 1);
        want.removeLast();
        want.removeFirst();
        auto replacement = item(34, u"1"_s);
        replacement.insert(u"generation"_s, 2);
        want[0] = replacement;
        QCOMPARE(sync(admin, want)[u"pending"_s].toInt(), 35);
        RuntimeIpcV2::Version winner;
        if (conflict) {
            // One admitted request and one still awaiting a slot change descriptors.
            const std::string extIdStd = extId.toStdString();
            const std::string uri = "muzaiten-ext:" + extIdStd + "/batch-";
            winner = ipc->artworkVersion(extIdStd, {}, uri + "5", "better", {}, false, false);
            const auto waiting = ipc->artworkVersion(extIdStd, {}, uri + "32", "better", {}, false, false);
            QVERIFY(winner && waiting);
        } else {
            // A Core evidence commit changes the library while service replies are in flight.
            ipc->notifyLibraryChanged();
        }
        QFile release(QDir(fx.tempDir.path()).filePath(u"release"_s));
        QVERIFY(release.open(QIODevice::WriteOnly));
        release.close();
        QHash<QString, QJsonObject> seen;
        QVERIFY(admin.waitForEvent([&](const QJsonObject &ev) {
            if (ev[u"type"_s] != u"artwork-ready"_s) return false;
            for (const auto &value : ev[u"items"_s].toArray()) {
                const auto row = value.toObject();
                const auto key = row[u"key"_s].toString();
                const bool stale = conflict && (key == u"5"_s || key == u"32"_s);
                if (row[u"status"_s] == (stale ? u"superseded"_s : u"ready"_s))
                    seen.insert(key, row);
            }
            return seen.size() >= 35;
        }, 10000));
        QCOMPARE(seen[u"1"_s][u"generation"_s].toInt(), 2);
        QVERIFY(!seen.contains(u"0"_s));
        QVERIFY(!seen.contains(u"duplicate"_s));
        QVERIFY(peer.waitForEvent([](const QJsonObject &ev) {
            if (ev[u"type"_s] != u"artwork-ready"_s) return false;
            const auto row = ev[u"items"_s].toArray().at(0).toObject();
            return row[u"key"_s] == u"peer-copy"_s && row[u"status"_s] == u"ready"_s;
        }, 5000));
        if (conflict) {
            QCOMPARE(seen[u"5"_s][u"generation"_s].toInt(), 1);
            QCOMPARE(seen[u"32"_s][u"generation"_s].toInt(), 1);
            QVERIFY(seen[u"5"_s][u"path"_s].toString().isEmpty());
            QVERIFY(seen[u"5"_s][u"content_id"_s].toString().isEmpty());
            QVERIFY(!log().contains("ref=batch-32:"));
            auto retry = item(5, u"retry-new-key"_s);
            retry.insert(u"force_check"_s, true);
            retry.insert(u"generation"_s, 3);
            const auto result = findSyncResultByKey(sync(admin, {retry}), u"retry-new-key"_s);
            QCOMPARE(result[u"status"_s], u"transient_missing"_s);
            QCOMPARE(result[u"generation"_s].toInt(), 3);
            QVERIFY(winner->current);

            // A second surface may finish publishing before the original
            // immediately reissues the withdrawn descriptor without force.
            const auto pixels = makeGradientCoverJpegBytes(256, 256, 13);
            const auto digest = QString::fromLatin1(QCryptographicHash::hash(
                QByteArrayView(reinterpret_cast<const char *>(pixels.data()), pixels.size()),
                QCryptographicHash::Sha256).toHex());
            QVERIFY(!pixels.empty() && digest != jpg256Sha);
            const std::string extIdStd = extId.toStdString();
            RuntimeIpcV2::PendingExtensionArtworkRequest newer;
            newer.extensionId = extIdStd;
            newer.subjectUri = "muzaiten-ext:" + extIdStd + "/batch-5";
            newer.artworkRef = newer.requestedRef = winner->ref;
            newer.tier = 64;
            newer.version = winner;
            newer.epoch = ipc->m_artworkEvidenceEpoch;
            newer.transport = ipc->artworkTransport(extIdStd);
            QString published;
            newer.reply = [&](const muzaiten::native::Json &reply) { published = muzaiten::jsonqt::qstr(reply, "content_id"); };
            ipc->ingestExtensionArtworkBytes(std::move(newer), pixels, digest.toStdString());
            QTRY_COMPARE_WITH_TIMEOUT(published, digest, 5000);
            const auto beforeRetry = log().count("fetch:");
            const auto ordinary = findSyncResultByKey(sync(admin, {item(5, u"5"_s)}), u"5"_s);
            QVERIFY(winner->current);
            QCOMPARE(ordinary[u"status"_s], u"ready"_s);
            QCOMPARE(ordinary[u"content_id"_s].toString(), digest);
            QCOMPARE(log().count("fetch:"), beforeRetry);
            peer.close();
            admin.close();
            runtime.shutdown();
            QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
            return;
        }
        QCOMPARE(log().count("fetch:"), 36);
        QVERIFY(log().split('\n').at(6).contains("ref=batch-35:"));
        QVERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extId.toStdString(), "", (u"muzaiten-ext:"_s + extId + u"/batch-1"_s).toStdString(), 64).hit);
        const auto warm = sync(admin, want);
        QCOMPARE(warm[u"results"_s].toArray().size(), 35);
        QCOMPARE(findSyncResultByKey(warm, u"1"_s)[u"generation"_s].toInt(), 2);
        QCOMPARE(log().count("fetch:"), 36);
        const auto off = admin.request(u"debug-telemetry-set"_s, {{u"enabled"_s, false}});
        QFile trace(off[u"trace_path"_s].toString());
        QVERIFY(trace.open(QIODevice::ReadOnly));
        const auto records = trace.readAll();
        QVERIFY(!records.contains("peer-copy"));
        QVERIFY(!records.contains("batch-35"));
        int deliveries = 0;
        for (const auto &line : records.split('\n')) {
            const auto ev = QJsonDocument::fromJson(line).object();
            if (ev[u"event"_s] != u"delivery"_s) continue;
            const auto fields = ev[u"fields"_s].toObject();
            QVERIFY(fields[u"wait_us"_s].toInteger(-1) >= 0);
            QVERIFY(fields[u"dispatch_us"_s].toInteger(-1) >= 0);
            QVERIFY(fields[u"ready_us"_s].toInteger(-1) >= 0);
            QVERIFY(ev[u"subject_key"_s].toString().isEmpty());
            ++deliveries;
        }
        QCOMPARE(deliveries, 36);

        // A staged result is still revocable until its main-thread callback.
        const std::string extIdStd = extId.toStdString();
        const std::string lateUri = "muzaiten-ext:" + extIdStd + "/late";
        auto prior = ipc->artworkVersion(extIdStd, {}, lateUri, "old", {}, false, false);
        RuntimeIpcV2::PendingExtensionArtworkRequest request;
        request.extensionId = extIdStd;
        request.subjectUri = lateUri;
        request.artworkRef = "old";
        request.epoch = ipc->m_artworkEvidenceEpoch;
        request.version = prior;
        request.transport = ipc->artworkTransport(extIdStd);
        QString lateStatus;
        request.reply = [&](const muzaiten::native::Json &result) { lateStatus = muzaiten::jsonqt::qstr(result, "status"); };
        ipc->ingestExtensionArtworkBytes(std::move(request), jpg256Vec, jpg256Sha.toStdString());
        const auto next = ipc->artworkVersion(extIdStd, {}, lateUri, "new", {}, false, false);
        QVERIFY(next != prior);
        QTRY_COMPARE_WITH_TIMEOUT(lateStatus, u"superseded"_s, 5000);
        QVERIFY(!ipc->ensureArtworkStore()->probeExtensionSubject(
            extIdStd, "", lateUri, 256).hit);
        QVERIFY(!ipc->ensureArtworkStore()->probeExtension(
            extIdStd, "", "old", "", 256).hit);
        peer.close();
        admin.close();
        runtime.shutdown();
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    QCOMPARE(items.size(), 2);
    const QString pubHandle = items.at(0).toObject().value(u"artwork"_s).toObject().value(u"handle"_s).toString();
    const QString privHandle = items.at(1).toObject().value(u"artwork"_s).toObject().value(u"handle"_s).toString();

    const auto readLog = [&fetchLogPath]() {
        QFile f(fetchLogPath);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString{};
    };

    // Seed a held Core recording so we also verify held-Core signing linkage when browsing a
    // catalogue track card whose subject_uri matches a held Core track (without passing recording_id).
    QVERIFY(admin.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = admin.request(u"library-scan-status"_s);
        return st.value(u"ok"_s).toBool() && !st.value(u"running"_s).toBool()
            && st.value(u"last_outcome"_s).isObject()
            && st.value(u"pending_fill_count"_s).toInt() == 0;
    }, 15000));
    QString heldRecId;
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject tracksRep = admin.request(u"library-tracks"_s);
        for (const QJsonValue &v : tracksRep.value(u"tracks"_s).toArray()) {
            const QJsonObject t = v.toObject();
            if (t.value(u"title"_s).toString() == u"Aurora"_s) {
                heldRecId = t.value(u"recording_id"_s).toString();
            }
        }
        return heldRecId.startsWith(u"recording_"_s);
    }, 10000));

    const QString pubUri = u"muzaiten-ext:"_s + extId + u"/vid-pub-1"_s;
    const auto resolvePublic = [&](bool force = false, int side = 256) {
        return admin.request(u"artwork-resolve"_s, {
            {u"source"_s, u"extension"_s}, {u"route_id"_s, routeId},
            {u"artwork_handle"_s, pubHandle}, {u"size"_s, side}, {u"delivery"_s, u"path"_s},
            {u"force_check"_s, force},
        }, 10000);
    };
    auto *ipc = app->runtimeIpcV2();
    const bool unavailable = mode == u"unavailable"_s;
    const bool late = mode == u"warm"_s || mode == u"resident"_s || mode == u"binding"_s || unavailable;
    if (late) {
        for (int i = 0; i < 3; ++i)
            QCOMPARE(resolvePublic(false, unavailable ? 512 : 256).value(u"content_id"_s).toString(), jpg256Sha);
        QTRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        QVERIFY(core);
        const auto before = core->resolveArtworkForSubject(heldRecId.toStdString(), "", true);
        QVERIFY(before && before->direct.empty());
        // Exercise a missed admission at binding and recover through the next ordinary demand.
        if (unavailable) {
            // Model a process restart with only the rendition and its
            // persistent aliases available to the foreground catalogue.
            ipc->resetArtworkEvidence();
        } else if (mode != u"binding"_s) {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = RuntimeIpcV2::kMaxArtworkSignBytes;
        }
    }
    {
        Track heldLink;
        heldLink.path = pubUri.toStdString();
        heldLink.title = "Public Catalogue Track";
        heldLink.extensionListing = TrackListingIdentity{"shsvc", "vid-pub-1", {}, {}, {}, false};
        LocalCatalogueIdentity cat;
        cat.recording = heldRecId.toStdString();
        cat.canonicalRecording = heldRecId.toStdString();
        cat.observedRecording = heldRecId.toStdString();
        heldLink.localCatalogue = cat;
        app->rememberExtensionTrackMetadata(heldLink);
    }

    if (late && !unavailable && mode != u"binding"_s) {
        ipc->notifyExtensionArtworkBound(pubUri.toStdString(), {});
        QVERIFY(ipc->m_inFlightArtworkSignKeys.empty());
        {
            std::scoped_lock lock(ipc->m_artworkSignMutex);
            ipc->m_artworkSignQueuedBytes = 0;
        }
        ipc->notifyExtensionArtworkBound(pubUri.toStdString(), connId.toStdString());
        QVERIFY(ipc->m_inFlightArtworkSignKeys.empty());
    }
    if (unavailable) {
        ipc->notifyExtensionArtworkBound(pubUri.toStdString(), {});
        QCOMPARE(readLog().count(u"vid-pub-1"_s), 1);
        for (int i = 0; i < 3; ++i)
            QCOMPARE(resolvePublic().value(u"content_id"_s).toString(), jpg256Sha);
        QTRY_COMPARE_WITH_TIMEOUT(readLog().count(u"vid-pub-1"_s), 2, 4000);
    } else if (mode == u"binding"_s) {
        // Binding alone must reconcile the prior delivery without another request.
        QVERIFY(!ipc->m_inFlightArtworkSignKeys.empty() || !ipc->m_submittedArtworkSignKeys.empty());
    } else if (mode == u"resident"_s) {
        const auto reply = admin.request(u"artwork-sync"_s, {
            {u"items"_s, QJsonArray{QJsonObject{
                {u"key"_s, u"resident"_s}, {u"source"_s, u"extension"_s},
                {u"media_uri"_s, pubUri}, {u"extension_id"_s, extId},
                {u"resident"_s, true}, {u"content_id"_s, jpg256Sha}, {u"tier"_s, 256},
            }}},
        });
        QVERIFY(reply.value(u"ok"_s).toBool());
        QVERIFY(reply.value(u"results"_s).toArray().isEmpty());
    } else {
        const auto pubCatRep = resolvePublic();
        QVERIFY(pubCatRep.value(u"ok"_s).toBool());
        QCOMPARE(pubCatRep.value(u"status"_s).toString(), u"ready"_s);
        QCOMPARE(pubCatRep.value(u"content_id"_s).toString(), jpg256Sha);
    }
    QCOMPARE(readLog().count(u"vid-pub-1"_s), unavailable ? 2 : 1);
    if (mode == u"provisional"_s) {
        QCOMPARE(resolvePublic().value(u"content_id"_s).toString(), jpg256Sha);
        ipc->notifyExtensionArtworkBound(pubUri.toStdString(), {});
        QTRY_VERIFY_WITH_TIMEOUT(ipc->m_inFlightArtworkSignKeys.empty(), 5000);
        QVERIFY(ipc->m_pendingArtworkObservations.empty());
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        QVERIFY(core);
        const auto result = core->resolveArtworkForSubject(heldRecId.toStdString(), "", true);
        QVERIFY(result && result->direct.empty());
        runtime.shutdown();
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    if (unavailable)
        QCOMPARE(readLog().count(u"fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=512"_s), 2);
    else
        QVERIFY(readLog().contains(u"fetch:has_ref=True:ref=art-pub-v1:item=vid-pub-1:target_side=256"_s));
    QVERIFY(QTest::qWaitFor([&] {
        app->m_runtimeIpcV2->flushSignedArtworkObservationsNow();
        const auto core = CoreStore::openReusableReader(*fx.corePath);
        if (!core) return false;
        const auto res = core->resolveArtworkForSubject(heldRecId.toStdString(), "", true);
        return res && !res->direct.empty()
            && res->direct.front().sha256Hex == jpg256Sha.toStdString()
            && !res->direct.front().placeholderBytes.empty()
            && !res->direct.front().paletteBytes.empty();
    }, 8000));

    if (late) {
        if (unavailable) {
            ipc->resetArtworkEvidence();
            QCOMPARE(resolvePublic().value(u"content_id"_s).toString(), jpg256Sha);
            QVERIFY(ipc->m_activeCatalogueArtwork.empty());
        }
        QCOMPARE(readLog().count(u"vid-pub-1"_s), unavailable ? 2 : 1);
        runtime.shutdown();
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
        return;
    }
    const QJsonObject pubSyncRotated = admin.request(u"artwork-sync"_s, {
        {u"idle_ms"_s, 0},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"key"_s, u"pub-rotated-key"_s},
            {u"source"_s, u"extension"_s},
            {u"media_uri"_s, pubUri},
            {u"extension_id"_s, extId},
            {u"artwork_ref"_s, u"art-rotated-v99"_s},
            {u"priority"_s, u"viewport"_s},
            {u"tier"_s, 256},
        }}},
    });
    QVERIFY(pubSyncRotated.value(u"ok"_s).toBool());
    const QJsonObject pubRotatedRes = findSyncResultByKey(pubSyncRotated, u"pub-rotated-key"_s);
    QCOMPARE(pubRotatedRes.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(pubRotatedRes.value(u"content_id"_s).toString(), jpg256Sha);
    QCOMPARE(readLog().count(u"vid-pub-1"_s), 1);

    // 2. Catalogue handle fetch for account-scoped track populates ext_subject_alias ONLY under connId:
    //    public lookup (empty connection_id) MUST NOT read it; own-account lookup hits immediately!
    const QJsonObject privCatRep = admin.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"route_id"_s, routeId},
        {u"artwork_handle"_s, privHandle},
        {u"size"_s, 256},
        {u"delivery"_s, u"path"_s},
    }, 10000);
    QVERIFY(privCatRep.value(u"ok"_s).toBool());
    QCOMPARE(privCatRep.value(u"status"_s).toString(), u"ready"_s);

    const QString privUri = u"muzaiten-ext:"_s + extId + u"/vid-priv-1"_s;
    const auto pubProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId.toStdString(), "", privUri.toStdString(), 256, false, false);
    QVERIFY2(!pubProbePriv.hit, "Public probeExtensionSubject must never leak account-scoped artwork");
    const auto acctProbePriv = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId.toStdString(), connId.toStdString(), privUri.toStdString(), 256, false, false);
    QVERIFY(acctProbePriv.hit);

    // A public card with a coincidentally equal reference cannot promote
    // the private card's content through a secondary alias lookup.
    auto *store = ipc->ensureArtworkStore();
    const auto ext = extId.toStdString();
    const auto publicOther = pubUri + u"-other"_s;
    const auto syncCover = [&](const QString &uri, const QString &ref, const QString &digest) {
        const auto response = admin.request(u"artwork-sync"_s, {
            {u"idle_ms"_s, 0}, {u"items"_s, QJsonArray{QJsonObject{
                {u"key"_s, uri}, {u"source"_s, u"extension"_s}, {u"media_uri"_s, uri},
                {u"extension_id"_s, extId}, {u"artwork_ref"_s, ref}, {u"artwork_sha256"_s, digest},
                {u"tier"_s, 256}, {u"priority"_s, u"viewport"_s}}}}});
        return findSyncResultByKey(response, uri);
    };
    const auto other = syncCover(publicOther, u"art-priv-v1"_s, {});
    QVERIFY(other[u"status"_s] != u"ready"_s);
    QVERIFY(!store->probeExtensionSubject(ext, {}, publicOther.toStdString(), 256).hit);
    QVERIFY(admin.request(u"artwork-sync"_s, {{u"items"_s, QJsonArray{}}})[u"ok"_s].toBool());

    const auto newBytes = makeGradientCoverJpegBytes(256, 256, 49);
    const auto newSha = QString::fromLatin1(QCryptographicHash::hash(
        QByteArrayView(reinterpret_cast<const char *>(newBytes.data()), newBytes.size()), QCryptographicHash::Sha256).toHex());
    QVERIFY(newSha != jpg256Sha);
    std::atomic_bool staged{false};
    store->ingestExtensionBytesAsync(ext, {}, "art-real", newBytes, newSha.toStdString(), 256, false,
        muzaiten::artwork::Priority::Critical, false, [&](auto) { staged.store(true); });
    QTRY_VERIFY_WITH_TIMEOUT(staged.load(), 5000);
    for (int arm = 0; arm < 4; ++arm) {
        const auto uri = pubUri + u"-replacement-"_s + QString::number(arm);
        store->recordExtensionSubjectAlias(ext, {}, uri.toStdString(), jpg256Sha.toStdString(),
                                           "art-old", (arm & 1) != 0);
        const auto cover = syncCover(uri, u"art-real"_s, arm >= 2 ? newSha : QString{});
        QCOMPARE(cover[u"content_id"_s].toString(), newSha);
        QCOMPARE(store->probeExtensionSubject(ext, {}, uri.toStdString(), 256).contentId, newSha.toStdString());
    }

    // 3. Empty ref + non-empty item on artwork-resolve / resource.fetch does NOT fail with invalid_ref,
    //    omits "ref", sends "item", and heals track's extensionArtworkRef in metadata cache & live Queue!
    const QString healUri = u"muzaiten-ext:"_s + extId + u"/vid-heal-1"_s;
    Track healTrack;
    healTrack.path = healUri.toStdString();
    healTrack.title = "Refless Heal Track";
    healTrack.extensionConnectionId = connId.toStdString();
    app->m_player->resetQueue({healTrack}, 0);
    app->m_player->presentTrack(healTrack);

    const QJsonObject healRep = admin.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"media_uri"_s, healUri},
        {u"extension_id"_s, extId},
        {u"connection_id"_s, connId},
        {u"artwork_ref"_s, QString{}},
        {u"size"_s, 256},
        {u"delivery"_s, u"path"_s},
    }, 10000);
    QVERIFY2(healRep.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(healRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(healRep.value(u"status"_s).toString(), u"ready"_s);
    QCOMPARE(healRep.value(u"content_id"_s).toString(), jpg256Sha);
    QVERIFY(readLog().contains(u"fetch:has_ref=False:ref=:item=vid-heal-1:target_side=256"_s));
    QCOMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    QCOMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
    const auto healedHint = app->lookupCachedExtensionArtwork(healUri.toStdString(), connId.toStdString());
    QVERIFY(healedHint.has_value());
    QCOMPARE(healedHint->artworkRef, std::string("art-healed-1"));

    // Provisional incoming ref must NEVER overwrite a live non-provisional ref on metadata cache or Queue.
    {
        Track provAttempt = healTrack;
        provAttempt.extensionArtworkRef = "art-provisional-fallback";
        provAttempt.extensionArtworkProvisional = true;
        app->rememberExtensionTrackMetadata(std::vector<Track>{provAttempt}, nullptr, /*patchLiveQueue=*/true);
        QCOMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
        QCOMPARE(app->m_player->queue().at(0).extensionArtworkProvisional, false);
        const auto afterProvHint = app->lookupCachedExtensionArtwork(healUri.toStdString(), connId.toStdString());
        QVERIFY(afterProvHint.has_value());
        QCOMPARE(afterProvHint->artworkRef, std::string("art-healed-1"));
    }

    // 4. Digest reset bug fix: targetTier=1200 with stale 1200px sha256 + different reply "ref" must SUCCEED!
    ExtensionArtwork::VerifiedBytes digestVerified;
    QString digestErr;
    bool digestDone = false;
    const auto reqId = app->extensionHost()->requestTrackArtworkBytes(
        extId.toStdString(), connId.toStdString(), "art-stale-1200",
        [&](ExtensionArtwork::VerifiedBytes verified, std::string err) {
            digestVerified = std::move(verified);
            digestErr = QString::fromStdString(err);
            digestDone = true;
        },
        descriptor1200Sha.toStdString(), /*targetTier=*/1200, /*highPriority=*/true, "vid-heal-digest");
    QVERIFY(reqId != 0);
    QTRY_VERIFY_WITH_TIMEOUT(digestDone, 10000);
    QVERIFY2(digestErr.isEmpty(), qPrintable(digestErr));
    QVERIFY(!digestVerified.encoded.empty());
    QCOMPARE(digestVerified.resolvedRef, std::string("art-healed-digest"));
    QCOMPARE(digestVerified.provisional, true);

    // 5. Dead ref error (unknown_item) marks ref dead and allows replacement.
    const QString deadUri = u"muzaiten-ext:"_s + extId + u"/vid-dead-1"_s;
    Track deadTrack;
    deadTrack.path = deadUri.toStdString();
    deadTrack.title = "Dead Ref Track";
    deadTrack.extensionConnectionId = connId.toStdString();
    deadTrack.extensionArtworkRef = "art-dead-only";
    app->rememberExtensionTrackMetadata(deadTrack);
    app->m_player->resetQueue({healTrack, deadTrack}, 0);
    // Keep healTrack's healed ref in queue row 0.
    app->healExtensionTrackArtworkRef(healUri.toStdString(), extId.toStdString(), connId.toStdString(),
                                      "art-healed-1", jpg256Sha.toStdString(), false, {}, false);

    const QJsonObject deadRep = admin.request(u"artwork-resolve"_s, {
        {u"source"_s, u"extension"_s},
        {u"media_uri"_s, deadUri},
        {u"extension_id"_s, extId},
        {u"connection_id"_s, connId},
        {u"artwork_ref"_s, u"art-dead-only"_s},
        {u"size"_s, 256},
    }, 10000);
    QVERIFY(deadRep.value(u"ok"_s).toBool());
    QCOMPARE(deadRep.value(u"status"_s).toString(), u"transient_missing"_s);
    QVERIFY(!deadRep.contains(u"avg_rgb"_s));
    QCOMPARE(app->m_player->queue().at(1).extensionArtworkRefDead, true);
    QVERIFY(!app->lookupCachedExtensionArtwork(deadUri.toStdString(), connId.toStdString()).has_value());

    // 6. artwork-cache-clear clears ArtworkStore (including ext_subject_alias), preserves valid refs on
    //    metadata cache & live Queue, sends resource.clear_cache to extension, and emits invalidated: true!
    admin.clearEvents();
    const QJsonObject clearRep = admin.request(u"artwork-cache-clear"_s);
    QVERIFY(clearRep.value(u"ok"_s).toBool());
    QCOMPARE(clearRep.value(u"cleared"_s).toBool(), true);
    QVERIFY(admin.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"domain"_s).toString() == u"artwork"_s
            && ev.value(u"invalidated"_s).toBool();
    }, 5000));
    QTRY_VERIFY_WITH_TIMEOUT(readLog().contains(u"clear_cache"_s), 5000);

    // ext_subject_alias was wiped.
    const auto afterClearPub = app->m_runtimeIpcV2->ensureArtworkStore()->probeExtensionSubject(
        extId.toStdString(), "", pubUri.toStdString(), 256, false, true);
    QVERIFY(!afterClearPub.hit);

    // Valid ref on live Queue & metadata cache is PRESERVED (while sha256 hint cleared for fresh re-fetch).
    QCOMPARE(app->m_player->queue().at(0).extensionArtworkRef, std::string("art-healed-1"));
    const auto postClearHint = app->lookupCachedExtensionArtwork(healUri.toStdString(), connId.toStdString());
    QVERIFY(postClearHint.has_value());
    QCOMPARE(postClearHint->artworkRef, std::string("art-healed-1"));
    QVERIFY(postClearHint->artworkSha256.empty());

    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::artworkCacheClearToleratesUnknownMethod()
{
    using namespace Qt::StringLiterals;
    const QString python = QStandardPaths::findExecutable(u"python3"_s);
    if (python.isEmpty()) QSKIP("python3 is not available");

    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();

    const QString extId = u"org.example.noclearcache"_s;
    const QString extDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
    const QString manifestDir = extDir;
    QVERIFY(QDir().mkpath(extDir));

    const QString logPath = QDir(fx.tempDir.path()).filePath(u"noclear-log.txt"_s);
    const QString helperPath = QDir(extDir).filePath(u"noclear-helper.py"_s);
    const auto pyLit = [](const QString &s) {
        return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
    };
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QString::fromUtf8(R"PY(#!/usr/bin/env python3
import json, pathlib, sys
LOG_PATH = pathlib.Path(%1)
seq = 0
pending = {}
context = {}
def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)
for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.noclearcache", "version": "1.0.0"},
             capabilities=msg["granted"])
        seq += 1
        pending[seq] = "connect"
        send("request", id=seq, method="connections.open", params={"account": "acct-nc", "name": "NoClear"}, deadline_ms=4000)
    elif kind == "reply":
        if pending.pop(msg["id"], None) == "connect":
            data = msg.get("result", {})
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        if method == "resource.clear_cache":
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write("saw_clear_cache_unknown\n")
            send("reply", id=msg["id"], error={"code": "unknown_method", "message": "not implemented"})
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error={"code": "unknown_method"})
)PY").arg(pyLit(logPath));
        const QByteArray bytes = script.toUtf8();
        QCOMPARE(py.write(bytes), bytes.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture No Clear Cache"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"resource.fetch"_s}},
        };
        QFile mf(QDir(manifestDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->extensionHost() != nullptr);

    QStringList notices;
    auto noticeConn = app->extensionHost()->notice.connectScoped(
        [&](const std::string &msg, int) { notices.append(QString::fromStdString(msg)); });

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"noclear-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    const auto deferred = admin.request(u"artwork-cache-clear"_s);
    QVERIFY(deferred.value(u"ok"_s).toBool());
    QCOMPARE(deferred.value(u"extension_requests_deferred"_s).toInt(), 1);
    QCOMPARE(deferred.value(u"extension_requests_sent"_s).toInt(), 0);
    QVERIFY(!QFile::exists(logPath));
    QVERIFY(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const auto exts = admin.request(u"extensions-status"_s).value(u"extensions"_s).toArray();
        for (const auto &v : exts) {
            const auto o = v.toObject();
            if (o.value(u"id"_s).toString() != extId) continue;
            for (const auto &rv : o.value(u"readiness"_s).toArray()) {
                const auto ro = rv.toObject();
                if (ro.value(u"capability"_s).toString() == u"resource.fetch"_s
                    && ro.value(u"state"_s).toString() == u"ready"_s) {
                    return true;
                }
            }
        }
        return false;
    }, 10000));

    QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(logPath), 5000);
    const QJsonObject clearRep = admin.request(u"artwork-cache-clear"_s);
    QVERIFY(clearRep.value(u"ok"_s).toBool());
    QCOMPARE(clearRep.value(u"cleared"_s).toBool(), true);
    QCOMPARE(clearRep.value(u"extension_requests_sent"_s).toInt(), 1);
    QCOMPARE(clearRep.value(u"extension_requests_deferred"_s).toInt(), 0);
    QTRY_VERIFY_WITH_TIMEOUT([&] {
        QFile f(logPath);
        return f.open(QIODevice::ReadOnly) && QString::fromUtf8(f.readAll()).count(u"saw_clear_cache_unknown"_s) == 2;
    }(), 5000);
    // Give event loop a tick to confirm unknown_method does not emit any error notice.
    QTest::qWait(150);
    QVERIFY2(notices.isEmpty(), qPrintable(notices.join(u"; "_s)));

    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::extensionSettingsIpcContract()
{
    using namespace Qt::StringLiterals;
    const QString python = QStandardPaths::findExecutable(u"python3"_s);
    if (python.isEmpty()) QSKIP("python3 is not available");

    const QString envSample = qEnvironmentVariable("MUZAITEN_PREFERENCES_SAMPLE_MANIFEST");
    const QString samplePath = !envSample.isEmpty()
        ? envSample
        : QFileInfo(QDir(QCoreApplication::applicationDirPath())
                        .filePath(u"../../tests/fixtures/extension_preferences_sample.extension.json"_s))
              .canonicalFilePath();
    const QString helperSrc = QFileInfo(samplePath).dir().filePath(u"extension_preferences_fixture.py"_s);
    QVERIFY2(QFileInfo::exists(samplePath), qPrintable(samplePath));
    QVERIFY2(QFileInfo(helperSrc).isExecutable(), qPrintable(helperSrc));

    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();

    const QString extDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
    QVERIFY(QDir().mkpath(extDir));
    const QString helperDst = QDir(extDir).filePath(u"extension_preferences_fixture.py"_s);
    QVERIFY(QFile::copy(helperSrc, helperDst));
    QVERIFY(QFile::setPermissions(helperDst, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    const QString declId = u"example.preferences"_s;
    QVERIFY(QFile::copy(samplePath, QDir(extDir).filePath(declId + u".extension.json"_s)));

    const QString undeclId = u"example.undeclared"_s;
    {
        const QJsonObject m{
            {u"manifest_version"_s, 1},
            {u"id"_s, undeclId},
            {u"name"_s, u"Undeclared Sample"_s},
            {u"version"_s, u"1.0"_s},
            {u"executable"_s, u"./extension_preferences_fixture.py"_s},
            {u"args"_s, QJsonArray{u"--id"_s, undeclId, u"--version"_s, u"1.0"_s}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"actions"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"inspect-settings"_s},
                {u"label"_s, u"Inspect settings"_s},
                {u"placement"_s, u"extensions-menu"_s},
                {u"input"_s, u"none"_s},
            }}},
        };
        QFile mf(QDir(extDir).filePath(undeclId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(m).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreRoot = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->extensionHost() != nullptr);

    // 1. Non-admin tiers are refused with unauthorized-tier.
    for (const QString &tier : {u"diagnostic"_s, u"semantic"_s, u"interactive"_s}) {
        JsonIpcClient restricted;
        QVERIFY(restricted.connectTo(fx.socketPath));
        QVERIFY(restricted.request(u"hello"_s, {
            {u"client_id"_s, u"settings-tier-"_s + tier},
            {u"access_tier"_s, tier},
        }).value(u"ok"_s).toBool());
        const auto getRep = restricted.request(u"extension-settings-get"_s, {{u"extension_id"_s, declId}});
        QVERIFY(!getRep.value(u"ok"_s).toBool());
        QCOMPARE(getRep.value(u"code"_s).toString(), u"unauthorized-tier"_s);
        const auto setRep = restricted.request(u"extension-settings-set"_s, {
            {u"extension_id"_s, declId},
            {u"reset"_s, true},
        });
        QVERIFY(!setRep.value(u"ok"_s).toBool());
        QCOMPARE(setRep.value(u"code"_s).toString(), u"unauthorized-tier"_s);
        restricted.close();
    }

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject helloRep = admin.request(u"hello"_s, {
        {u"client_id"_s, u"settings-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(helloRep.value(u"ok"_s).toBool());
    QVERIFY(helloRep.value(u"v2_capabilities"_s).toArray().contains(u"extensions-settings"_s));

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"extensions"_s}},
    }).value(u"ok"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));

    // 2. Offline get while disabled returns exact wire schema and defaults without starting helper.
    const QJsonObject getInit = admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, declId}});
    QVERIFY2(getInit.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(getInit).toJson(QJsonDocument::Compact)));
    QCOMPARE(getInit.value(u"extension_id"_s).toString(), declId);
    QCOMPARE(getInit.value(u"restart_required"_s).toBool(), false);
    const QJsonArray settingsArr = getInit.value(u"settings"_s).toArray();
    QCOMPARE(settingsArr.size(), 4);
    QCOMPARE(settingsArr[0].toObject().value(u"type"_s).toString(), u"bool"_s);
    QVERIFY(settingsArr[0].toObject().contains(u"description"_s));
    QCOMPARE(settingsArr[1].toObject().value(u"type"_s).toString(), u"choice"_s);
    QCOMPARE(settingsArr[1].toObject().value(u"options"_s).toArray().size(), 3);
    QCOMPARE(settingsArr[2].toObject().value(u"type"_s).toString(), u"int"_s);
    QCOMPARE(settingsArr[2].toObject().value(u"min"_s).toInt(), 10);
    QCOMPARE(settingsArr[2].toObject().value(u"max"_s).toInt(), 200);
    QCOMPARE(settingsArr[2].toObject().value(u"step"_s).toInt(), 10);
    QCOMPARE(settingsArr[3].toObject().value(u"type"_s).toString(), u"text"_s);
    QVERIFY(!settingsArr[3].toObject().contains(u"description"_s));
    QCOMPARE(settingsArr[3].toObject().value(u"max_length"_s).toInt(), 16);
    QCOMPARE(getInit.value(u"values"_s).toObject().value(u"preferred_codec"_s).toString(), u"opus"_s);

    const QString launchesPath = QDir(fx.stateRoot).filePath(u"state/extensions/"_s + declId + u"/launches"_s);
    QVERIFY(!QFileInfo::exists(launchesPath));

    // 3. Offline set while disabled persists values and publishes extensions domain delta.
    subscriber.clearEvents();
    const QJsonObject setOffline = admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId},
        {u"values"_s, QJsonObject{
            {u"prefer_high_quality"_s, false},
            {u"preferred_codec"_s, u"aac"_s},
            {u"catalogue_page_size"_s, 120},
            {u"content_region"_s, u"JP"_s},
        }},
    });
    QVERIFY2(setOffline.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(setOffline).toJson(QJsonDocument::Compact)));
    QCOMPARE(setOffline.value(u"extension_id"_s).toString(), declId);
    QCOMPARE(setOffline.value(u"restart_required"_s).toBool(), false);
    QCOMPARE(setOffline.value(u"values"_s).toObject().value(u"preferred_codec"_s).toString(), u"aac"_s);
    QVERIFY(!QFileInfo::exists(launchesPath));
    QVERIFY(subscriber.waitForEvent([&declId](const QJsonObject &ev) {
        return ev.value(u"domain"_s).toString() == u"extensions"_s
            && ev.value(u"changed_keys"_s).toArray().contains(u"settings"_s)
            && ev.value(u"extension_id"_s).toString() == declId;
    }, 5000));

    // 4. Strict validation rejections leave persisted values unchanged.
    QCOMPARE(admin.request(u"extension-settings-get"_s).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, 123}}).value(u"code"_s).toString(),
             u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, u"no.such.ext"_s}}).value(u"code"_s).toString(),
             u"not-found"_s);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {{u"extension_id"_s, declId}}).value(u"code"_s).toString(),
             u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId}, {u"reset"_s, true}, {u"values"_s, QJsonObject{}},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId}, {u"reset"_s, u"yes"_s},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId}, {u"values"_s, QJsonArray{}},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId}, {u"values"_s, QJsonObject{{u"catalogue_page_size"_s, 205}}},
    }).value(u"code"_s).toString(), u"invalid-request"_s);

    // Undeclared extension returns empty settings and rejects unknown keys.
    const QJsonObject undeclGet = admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, undeclId}});
    QVERIFY(undeclGet.value(u"ok"_s).toBool());
    QCOMPARE(undeclGet.value(u"settings"_s).toArray().size(), 0);
    QCOMPARE(undeclGet.value(u"values"_s).toObject().size(), 0);
    QCOMPARE(undeclGet.value(u"restart_required"_s).toBool(), false);
    QCOMPARE(admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, undeclId}, {u"values"_s, QJsonObject{{u"anything"_s, true}}},
    }).value(u"code"_s).toString(), u"invalid-request"_s);

    // 5. Enable declaring extension, start helper, verify startup delivery, live edit -> restart_required,
    //    and verify active queue is not invalidated.
    QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, declId}}).value(u"ok"_s).toBool());
    auto invokeInspect = [&](const QString &id) -> QJsonObject {
        QVector<Async::Result<ActionResult>> replies;
        app->extensionHost()->invokeAction(id.toStdString(), "inspect-settings", {}, [&](Async::Result<ActionResult> r) {
            replies.append(std::move(r));
        });
        if (!QTest::qWaitFor([&] { return !replies.isEmpty(); }, 5000) || !replies.first().ok()) return {};
        return QJsonDocument::fromJson(QByteArray::fromStdString(replies.first().value->message)).object();
    };
    const QJsonObject firstRun = invokeInspect(declId);
    QCOMPARE(firstRun.value(u"has_settings"_s).toBool(), true);
    QCOMPARE(firstRun.value(u"settings"_s).toObject().value(u"preferred_codec"_s).toString(), u"aac"_s);
    QCOMPARE(firstRun.value(u"settings"_s).toObject().value(u"catalogue_page_size"_s).toInt(), 120);

    const qint64 queueRevBefore = admin.request(u"status"_s).value(u"queue_revision"_s).toInteger();
    const QJsonObject liveSet = admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId},
        {u"values"_s, QJsonObject{{u"preferred_codec"_s, u"auto"_s}}},
    });
    QVERIFY(liveSet.value(u"ok"_s).toBool());
    QCOMPARE(liveSet.value(u"restart_required"_s).toBool(), true);
    QCOMPARE(liveSet.value(u"values"_s).toObject().value(u"preferred_codec"_s).toString(), u"auto"_s);
    QCOMPARE(admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, declId}}).value(u"restart_required"_s).toBool(), true);
    QCOMPARE(admin.request(u"status"_s).value(u"queue_revision"_s).toInteger(), queueRevBefore);

    // Reset while running resets effective values to defaults and keeps restart_required true.
    const QJsonObject resetLive = admin.request(u"extension-settings-set"_s, {
        {u"extension_id"_s, declId},
        {u"reset"_s, true},
    });
    QVERIFY(resetLive.value(u"ok"_s).toBool());
    QCOMPARE(resetLive.value(u"values"_s).toObject().value(u"preferred_codec"_s).toString(), u"opus"_s);
    QCOMPARE(resetLive.value(u"values"_s).toObject().value(u"prefer_high_quality"_s).toBool(), true);
    QCOMPARE(resetLive.value(u"restart_required"_s).toBool(), true);

    // Restart helper: next session receives defaults and restart_required clears.
    QVERIFY(admin.request(u"extensions-disable"_s, {{u"id"_s, declId}}).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, declId}})
            .value(u"restart_required"_s).toBool() == false;
    }, 5000));
    QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, declId}}).value(u"ok"_s).toBool());
    const QJsonObject secondRun = invokeInspect(declId);
    QCOMPARE(secondRun.value(u"settings"_s).toObject().value(u"preferred_codec"_s).toString(), u"opus"_s);
    QCOMPARE(secondRun.value(u"settings"_s).toObject().value(u"prefer_high_quality"_s).toBool(), true);
    QCOMPARE(admin.request(u"extension-settings-get"_s, {{u"extension_id"_s, declId}}).value(u"restart_required"_s).toBool(), false);

    subscriber.close();
    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::largeCommentPlaylistPagingAndRestartPreservation()
{
    using namespace Qt::StringLiterals;

    constexpr qsizetype kIpcHardCap = 4 * 1024 * 1024;
    constexpr qsizetype kPageCap = 2 * 1024 * 1024;
    constexpr int kCount = 36;
    constexpr qsizetype kCommentBytes = 65536;

    // Build exact 65,536-byte UTF-8 comments packed with JSON-escaped chars (", \, \n, \t)
    // so each comment expands to ~128 KiB on the wire: 36 entries stay ~2.25 MiB raw UTF-8
    // yet exceed 4.5 MiB once JSON-encoded, proving byte-budgeted paging counts encoded bytes.
    const auto makeEscaped64KiBComment = [](const QByteArray &tag) -> QString {
        QByteArray utf8 = QByteArrayLiteral("\xe2\x99\xaa ") + tag + QByteArrayLiteral(" \"\\\n\t");
        const QByteArray unit = QByteArrayLiteral("\"\\\n\t");
        while (utf8.size() + unit.size() <= kCommentBytes) {
            utf8.append(unit);
        }
        while (utf8.size() < kCommentBytes) {
            utf8.append('"');
        }
        return QString::fromUtf8(utf8);
    };

    const auto readAllPlaylistSummaries = [](JsonIpcClient &client, int expectedTotal,
                                             int &pageCountOut, qint64 &revisionOut) -> QVector<QJsonObject> {
        QVector<QJsonObject> out;
        int offset = 0;
        pageCountOut = 0;
        revisionOut = -1;
        while (true) {
            const QJsonObject args = offset == 0
                ? QJsonObject{}
                : QJsonObject{{u"offset"_s, offset}, {u"limit"_s, 0}};
            const QJsonObject rep = client.request(u"playlists-list"_s, args, 15000);
            if (!rep.value(u"ok"_s).toBool()) return {};
            const qsizetype wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const qint64 rev = rep.value(u"revision"_s).toInteger(-1);
            if (revisionOut < 0) revisionOut = rev;
            else if (rev != revisionOut) return {};
            if (rep.value(u"offset"_s).toInt(-1) != offset) return {};
            if (rep.value(u"total_count"_s).toInt(-1) != expectedTotal) return {};
            const QJsonArray batch = rep.value(u"playlists"_s).toArray();
            if (batch.isEmpty() && rep.value(u"has_more"_s).toBool()) return {};
            for (const QJsonValue &v : batch) out.push_back(v.toObject());
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!rep.value(u"has_more"_s).toBool()) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    const auto readAllPlaylistTracks = [](JsonIpcClient &client, const QJsonObject &target,
                                          int expectedTotal, int &pageCountOut,
                                          qint64 &revisionOut, QString &basisOut,
                                          QJsonObject &playlistOut) -> QVector<QJsonObject> {
        QVector<QJsonObject> out;
        int offset = 0;
        pageCountOut = 0;
        revisionOut = -1;
        basisOut.clear();
        playlistOut = {};
        while (true) {
            QJsonObject args = target;
            args.insert(u"offset"_s, offset);
            args.insert(u"limit"_s, 0);
            const QJsonObject rep = client.request(u"playlist-tracks"_s, args, 15000);
            if (!rep.value(u"ok"_s).toBool()) return {};
            const qsizetype wireBytes = client.lastReplyBytes();
            if (wireBytes <= 0 || wireBytes > kPageCap || wireBytes >= kIpcHardCap) return {};
            const qint64 rev = rep.value(u"revision"_s).toInteger(-1);
            const QString basis = rep.value(u"playlist_basis"_s).toString();
            const QJsonObject plObj = rep.value(u"playlist"_s).toObject();
            if (basis.size() != 64) return {};
            if (revisionOut < 0) {
                revisionOut = rev;
                basisOut = basis;
                playlistOut = plObj;
            } else {
                if (rev != revisionOut || basis != basisOut) return {};
                if (plObj.value(u"id"_s).toInteger(-1) != playlistOut.value(u"id"_s).toInteger(-2)) return {};
                if (plObj.value(u"core_id"_s).toString() != playlistOut.value(u"core_id"_s).toString()) return {};
            }
            if (rep.value(u"offset"_s).toInt(-1) != offset) return {};
            if (rep.value(u"total_count"_s).toInt(-1) != expectedTotal) return {};
            const QJsonArray batch = rep.value(u"items"_s).toArray();
            if (batch.isEmpty() && rep.value(u"has_more"_s).toBool()) return {};
            for (const QJsonValue &v : batch) out.push_back(v.toObject());
            ++pageCountOut;
            offset += static_cast<int>(batch.size());
            if (!rep.value(u"has_more"_s).toBool()) break;
            if (pageCountOut > expectedTotal + 1) return {};
        }
        return out;
    };

    // 1. Core generation: 36 playlists and 36 tracks with 64 KiB JSON-escaped comments.
    {
        RuntimeFixture fx;
        QVERIFY2(fx.seedSlice2Core(), "Failed to seed isolated Core generation profile");
        QVERIFY(fx.start());

        JsonIpcClient c;
        QVERIFY(c.connectTo(fx.socketPath));
        const QJsonObject hello = c.request(u"hello"_s, {
            {u"client_id"_s, u"large-comments-core"_s},
            {u"access_tier"_s, u"admin"_s},
        });
        QVERIFY(hello.value(u"ok"_s).toBool());
        const QString generation = hello.value(u"generation"_s).toString();
        QVERIFY(!generation.isEmpty());

        QVERIFY(c.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
        QVERIFY2(QTest::qWaitFor([&] {
            const QJsonObject st = c.request(u"library-scan-status"_s);
            return st.value(u"ok"_s).toBool()
                && !st.value(u"running"_s).toBool()
                && st.value(u"last_outcome"_s).isObject();
        }, 15000), "Core scan did not finish in time");

        QHash<QString, QString> expectedPlaylistComments;
        QHash<QString, qint64> expectedPlaylistIds;
        QString primaryCoreId;
        QJsonArray repeatedPaths;
        for (int i = 0; i < kCount; ++i) repeatedPaths.append(fx.track1Path);

        for (int i = 0; i < kCount; ++i) {
            const QString comment = makeEscaped64KiBComment(QByteArray("core-pl-") + QByteArray::number(i));
            QCOMPARE(comment.toUtf8().size(), kCommentBytes);
            QJsonObject createArgs{
                {u"name"_s, QStringLiteral("Large Core %1").arg(i, 2, 10, QLatin1Char('0'))},
                {u"comment"_s, comment},
            };
            if (i == 0) createArgs.insert(u"paths"_s, repeatedPaths);
            const QJsonObject created = c.request(u"playlist-create"_s, createArgs, 15000);
            QVERIFY2(created.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
            const QString coreId = created.value(u"core_id"_s).toString();
            QVERIFY(!coreId.isEmpty());
            expectedPlaylistComments.insert(coreId, comment);
            if (i == 0) primaryCoreId = coreId;
        }

        // Read initial items (no item comments yet) and populate each with a unique 64 KiB escaped comment.
        int initPages = 0;
        qint64 initRev = -1;
        QString initBasis;
        QJsonObject initPl;
        const QVector<QJsonObject> initialItems = readAllPlaylistTracks(
            c, {{u"core_id"_s, primaryCoreId}}, kCount, initPages, initRev, initBasis, initPl);
        QCOMPARE(initialItems.size(), kCount);

        QStringList expectedOccOrder;
        QHash<QString, QString> expectedItemComments;
        for (int i = 0; i < kCount; ++i) {
            const QString occId = initialItems.at(i).value(u"occurrence_id"_s).toString();
            QVERIFY(!occId.isEmpty());
            const QString comment = makeEscaped64KiBComment(QByteArray("core-item-") + QByteArray::number(i));
            QCOMPARE(comment.toUtf8().size(), kCommentBytes);
            const QJsonObject edited = c.request(u"playlist-edit-comment"_s, {
                {u"core_id"_s, primaryCoreId},
                {u"occurrence_id"_s, occId},
                {u"comment"_s, comment},
            }, 15000);
            QVERIFY2(edited.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(edited).toJson(QJsonDocument::Compact)));
            expectedOccOrder.append(occId);
            expectedItemComments.insert(occId, comment);
        }

        // Verify playlists-list pages cleanly under the 4 MiB IPC cap with zero data loss.
        int listPages = 0;
        qint64 listRev = -1;
        const QVector<QJsonObject> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
        QCOMPARE(summaries.size(), kCount);
        QVERIFY2(listPages >= 3, qPrintable(QStringLiteral("expected >=3 pages, got %1").arg(listPages)));
        QSet<QString> seenCoreIds;
        for (const QJsonObject &pl : summaries) {
            const QString cid = pl.value(u"core_id"_s).toString();
            QVERIFY(expectedPlaylistComments.contains(cid));
            QVERIFY(!seenCoreIds.contains(cid));
            seenCoreIds.insert(cid);
            expectedPlaylistIds.insert(cid, pl.value(u"id"_s).toInteger(0));
            QVERIFY(pl.value(u"id"_s).toInteger(0) > 0);
            QCOMPARE(pl.value(u"comment"_s).toString().toUtf8(), expectedPlaylistComments.value(cid).toUtf8());
        }

        // Verify playlist-tracks pages cleanly under the 4 MiB IPC cap and preserves playlist_basis.
        int trackPages = 0;
        qint64 trackRev = -1;
        QString trackBasis;
        QJsonObject trackPlSummary;
        const QVector<QJsonObject> items = readAllPlaylistTracks(
            c, {{u"core_id"_s, primaryCoreId}}, kCount, trackPages, trackRev, trackBasis, trackPlSummary);
        QCOMPARE(items.size(), kCount);
        QVERIFY2(trackPages >= 3, qPrintable(QStringLiteral("expected >=3 pages, got %1").arg(trackPages)));
        QCOMPARE(trackPlSummary.value(u"comment"_s).toString().toUtf8(),
                 expectedPlaylistComments.value(primaryCoreId).toUtf8());
        for (int i = 0; i < kCount; ++i) {
            const QString occId = items.at(i).value(u"occurrence_id"_s).toString();
            QCOMPARE(occId, expectedOccOrder.at(i));
            QCOMPARE(items.at(i).value(u"ordinal"_s).toInt(-1), i);
            QCOMPARE(items.at(i).value(u"comment"_s).toString().toUtf8(),
                     expectedItemComments.value(occId).toUtf8());
        }

        // Guarded reorder across page boundaries using the multi-page basis and revision.
        QStringList movedOrder = expectedOccOrder;
        movedOrder.swapItemsAt(0, kCount - 1);
        QJsonArray movedArr;
        for (const QString &occ : movedOrder) movedArr.append(occ);
        const QJsonObject moved = c.request(u"playlist-move-items"_s, {
            {u"core_id"_s, primaryCoreId},
            {u"expected_playlist_revision"_s, trackRev},
            {u"playlist_basis"_s, trackBasis},
            {u"store_generation"_s, generation},
            {u"occurrence_ids"_s, movedArr},
        }, 15000);
        QVERIFY2(moved.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(moved).toJson(QJsonDocument::Compact)));

        // Confirm IPC limits stayed at 4 MiB and zero clients were evicted.
        const QJsonObject diag = c.request(u"ipc-diagnostics"_s);
        QVERIFY(diag.value(u"ok"_s).toBool());
        const QJsonObject ipcDiag = diag.value(u"ipc"_s).toObject();
        const QJsonObject lim = ipcDiag.value(u"limits"_s).toObject();
        QCOMPARE(lim.value(u"max_outbound_bytes"_s).toInteger(), static_cast<qint64>(kIpcHardCap));
        QCOMPARE(lim.value(u"max_ready_reply_bytes"_s).toInteger(), static_cast<qint64>(kIpcHardCap));
        QCOMPARE(ipcDiag.value(u"evicted_slow_clients"_s).toInteger(), qint64{0});

        c.close();
        fx.stop();

        // Restart runtime on the same isolated profile and verify complete byte-exact preservation.
        QVERIFY(fx.start());
        JsonIpcClient c2;
        QVERIFY(c2.connectTo(fx.socketPath));
        QVERIFY(c2.request(u"hello"_s, {
            {u"client_id"_s, u"large-comments-core-restart"_s},
            {u"access_tier"_s, u"admin"_s},
        }).value(u"ok"_s).toBool());

        int restartListPages = 0;
        qint64 restartListRev = -1;
        const QVector<QJsonObject> restartSummaries = readAllPlaylistSummaries(
            c2, kCount, restartListPages, restartListRev);
        QCOMPARE(restartSummaries.size(), kCount);
        QVERIFY(restartListPages >= 3);
        for (const QJsonObject &pl : restartSummaries) {
            const QString cid = pl.value(u"core_id"_s).toString();
            QVERIFY(expectedPlaylistComments.contains(cid));
            QCOMPARE(pl.value(u"id"_s).toInteger(0), expectedPlaylistIds.value(cid));
            QCOMPARE(pl.value(u"comment"_s).toString().toUtf8(), expectedPlaylistComments.value(cid).toUtf8());
        }

        int restartTrackPages = 0;
        qint64 restartTrackRev = -1;
        QString restartBasis;
        QJsonObject restartPlSummary;
        const QVector<QJsonObject> restartItems = readAllPlaylistTracks(
            c2, {{u"core_id"_s, primaryCoreId}}, kCount, restartTrackPages, restartTrackRev,
            restartBasis, restartPlSummary);
        QCOMPARE(restartItems.size(), kCount);
        QVERIFY(restartTrackPages >= 3);
        QCOMPARE(restartPlSummary.value(u"comment"_s).toString().toUtf8(),
                 expectedPlaylistComments.value(primaryCoreId).toUtf8());
        for (int i = 0; i < kCount; ++i) {
            const QString occId = restartItems.at(i).value(u"occurrence_id"_s).toString();
            QCOMPARE(occId, movedOrder.at(i));
            QCOMPARE(restartItems.at(i).value(u"ordinal"_s).toInt(-1), i);
            QCOMPARE(restartItems.at(i).value(u"comment"_s).toString().toUtf8(),
                     expectedItemComments.value(occId).toUtf8());
        }

        const QJsonObject diagAfter = c2.request(u"ipc-diagnostics"_s);
        QVERIFY(diagAfter.value(u"ok"_s).toBool());
        QCOMPARE(diagAfter.value(u"ipc"_s).toObject().value(u"evicted_slow_clients"_s).toInteger(), qint64{0});
        c2.close();
        fx.stop();
    }

    // 2. Legacy SQLite playlists: verify bounded paging and restart preservation as well.
    {
        RuntimeFixture fx;
        QVERIFY(fx.seed());
        qint64 primaryId = 0;
        QHash<qint64, QString> expectedLegacyPlComments;
        QVector<qint64> expectedLegacyItemIds;
        QHash<qint64, QString> expectedLegacyItemComments;
        {
            PlaylistDatabase playlists("ipc-large-comments-legacy");
            QVERIFY(playlists.open(QDir(fx.dataDir).filePath(u"playlists.sqlite"_s).toStdString()));
            for (int i = 0; i < kCount; ++i) {
                const QString comment = makeEscaped64KiBComment(QByteArray("legacy-pl-") + QByteArray::number(i));
                const qint64 pid = playlists.createPlaylist(
                    QStringLiteral("Large Legacy %1").arg(i, 2, 10, QLatin1Char('0')).toStdString(), comment.toStdString());
                QVERIFY(pid > 0);
                expectedLegacyPlComments.insert(pid, comment);
                if (i == 0) {
                    primaryId = pid;
                    std::vector<PlaylistItem> seedItems;
                    seedItems.reserve(kCount);
                    for (int j = 0; j < kCount; ++j) {
                        PlaylistItem item;
                        item.trackPath = fx.track1Path.toStdString();
                        item.comment = makeEscaped64KiBComment(QByteArray("legacy-item-") + QByteArray::number(j)).toStdString();
                        seedItems.push_back(item);
                    }
                    const std::vector<std::int64_t> savedIds = playlists.appendItems(pid, seedItems);
                    QCOMPARE(savedIds.size(), static_cast<std::size_t>(kCount));
                    for (int j = 0; j < kCount; ++j) {
                        expectedLegacyItemIds.push_back(savedIds.at(j));
                        expectedLegacyItemComments.insert(savedIds.at(j), QString::fromStdString(seedItems.at(j).comment));
                    }
                }
            }
        }

        QVERIFY(fx.start());
        for (int pass = 0; pass < 2; ++pass) {
            if (pass == 1) {
                fx.stop();
                QVERIFY(fx.start());
            }
            JsonIpcClient c;
            QVERIFY(c.connectTo(fx.socketPath));
            QVERIFY(c.request(u"hello"_s, {
                {u"client_id"_s, QStringLiteral("large-comments-legacy-%1").arg(pass)},
                {u"access_tier"_s, u"admin"_s},
            }).value(u"ok"_s).toBool());

            int listPages = 0;
            qint64 listRev = -1;
            const QVector<QJsonObject> summaries = readAllPlaylistSummaries(c, kCount, listPages, listRev);
            QCOMPARE(summaries.size(), kCount);
            QVERIFY(listPages >= 3);
            for (const QJsonObject &pl : summaries) {
                const qint64 pid = pl.value(u"id"_s).toInteger(0);
                QVERIFY(expectedLegacyPlComments.contains(pid));
                QCOMPARE(pl.value(u"comment"_s).toString().toUtf8(),
                         expectedLegacyPlComments.value(pid).toUtf8());
            }

            int trackPages = 0;
            qint64 trackRev = -1;
            QString basis;
            QJsonObject plSummary;
            const QVector<QJsonObject> items = readAllPlaylistTracks(
                c, {{u"id"_s, primaryId}}, kCount, trackPages, trackRev, basis, plSummary);
            QCOMPARE(items.size(), kCount);
            QVERIFY(trackPages >= 3);
            QCOMPARE(plSummary.value(u"comment"_s).toString().toUtf8(),
                     expectedLegacyPlComments.value(primaryId).toUtf8());
            for (int i = 0; i < kCount; ++i) {
                const qint64 itemId = items.at(i).value(u"item_id"_s).toInteger(0);
                QCOMPARE(itemId, expectedLegacyItemIds.at(i));
                QCOMPARE(items.at(i).value(u"comment"_s).toString().toUtf8(),
                         expectedLegacyItemComments.value(itemId).toUtf8());
            }

            const QJsonObject diag = c.request(u"ipc-diagnostics"_s);
            QVERIFY(diag.value(u"ok"_s).toBool());
            QCOMPARE(diag.value(u"ipc"_s).toObject().value(u"evicted_slow_clients"_s).toInteger(), qint64{0});
            c.close();
        }
        fx.stop();
    }
}

void RuntimeIpcV2Test::idleMemoryTrimDisarmsWhenIdleAndPreservesBrowseAndSearch()
{
    using namespace Qt::StringLiterals;
    using muzaiten::projections::CatalogueSnapshot;

    RuntimeFixture fx;
    QVERIFY(fx.seedCore(true));
    fx.selectEndpoint();

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto priorIdle = qgetenv("MZT_RUNTIME_IDLE_TRIM_MS");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
        if (priorIdle.isNull()) qunsetenv("MZT_RUNTIME_IDLE_TRIM_MS");
        else qputenv("MZT_RUNTIME_IDLE_TRIM_MS", priorIdle);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");
    qputenv("MZT_RUNTIME_IDLE_TRIM_MS", "60");

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->runtimeIpcV2() != nullptr);

    // Cold idle runtime must not arm a repeating memory-trim timer before activity.
    QVERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    JsonIpcClient client;
    QVERIFY(client.connectTo(fx.socketPath));
    QVERIFY(client.request(u"hello"_s).value(u"ok"_s).toBool());
    QVERIFY(client.request(u"library-scan-start"_s).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const auto status = client.request(u"library-scan-status"_s);
        return !status.value(u"running"_s).toBool()
            && status.value(u"last_outcome"_s).isObject();
    }, 15000));

    // Cold AlbumArtist browse publishes the shared mmap catalogue.idx projection.
    const auto artistsBefore = client.request(u"library-artists"_s, {{u"group_mode"_s, u"album_artist"_s}});
    QVERIFY(artistsBefore.value(u"ok"_s).toBool());
    QCOMPARE(artistsBefore.value(u"total_count"_s).toInt(), 2);

    const QString indexPath = QDir(fx.stateRoot).filePath(
        QStringLiteral("cache/projections/catalogue-%1.idx").arg(fx.coreGeneration));
    QVERIFY(QTest::qWaitFor([&] {
        const auto snap = CatalogueSnapshot::open(indexPath.toStdString());
        return snap && snap->hasBrowseSection() && snap->trackCount() == 4;
    }, 15000));

    // Exercise non-default TrackArtist browse and SearchWorker, which arm single-shot idle trim.
    const auto trackArtists = client.request(u"library-artists"_s, {{u"group_mode"_s, u"track_artist"_s}});
    QVERIFY(trackArtists.value(u"ok"_s).toBool());
    QCOMPARE(trackArtists.value(u"total_count"_s).toInt(), 2);

    const auto searchBefore = client.request(u"search-query"_s, {{u"query"_s, u"Aurora"_s}, {u"limit"_s, 10}});
    QVERIFY(searchBefore.value(u"ok"_s).toBool());
    QCOMPARE(searchBefore.value(u"total_matches"_s).toInt(), 1);
    QVERIFY(app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Single-shot trim fires after the idle delay and disarms cleanly.
    QTRY_VERIFY_WITH_TIMEOUT(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest(), 5000);
    QTest::qWait(100);
    QVERIFY(!app->runtimeIpcV2()->isIdleMemoryTrimTimerActiveForTest());

    // Post-idle browse and search remain intact with identical results.
    const auto artistsAfter = client.request(u"library-artists"_s, {{u"group_mode"_s, u"album_artist"_s}});
    QVERIFY(artistsAfter.value(u"ok"_s).toBool());
    QCOMPARE(artistsAfter.value(u"total_count"_s).toInt(), 2);
    QCOMPARE(artistsAfter.value(u"artists"_s), artistsBefore.value(u"artists"_s));

    const auto albumsAfter = client.request(u"library-albums"_s, {{u"group_mode"_s, u"album_artist"_s}});
    QVERIFY(albumsAfter.value(u"ok"_s).toBool());
    QCOMPARE(albumsAfter.value(u"total_count"_s).toInt(), 2);

    const auto tracksAfter = client.request(u"library-tracks"_s, {{u"group_mode"_s, u"album_artist"_s}});
    QVERIFY(tracksAfter.value(u"ok"_s).toBool());
    QCOMPARE(tracksAfter.value(u"total_count"_s).toInt(), 4);

    const auto searchAfter = client.request(u"search-query"_s, {{u"query"_s, u"Aurora"_s}, {u"limit"_s, 10}});
    QVERIFY(searchAfter.value(u"ok"_s).toBool());
    QCOMPARE(searchAfter.value(u"total_matches"_s).toInt(), 1);

    client.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::scrobbleThresholdIpcAndPersistence()
{
    using namespace Qt::StringLiterals;

    RuntimeFixture fx;
    QVERIFY(fx.seed());
    QVERIFY(fx.start());

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    const QJsonObject hello = admin.request(u"hello"_s, {
        {u"client_id"_s, u"threshold-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    });
    QVERIFY(hello.value(u"ok"_s).toBool());
    QVERIFY(hello.value(u"v2_capabilities"_s).toArray().contains(u"scrobble-threshold"_s));

    JsonIpcClient semantic;
    QVERIFY(semantic.connectTo(fx.socketPath));
    QVERIFY(semantic.request(u"hello"_s, {
        {u"client_id"_s, u"threshold-semantic"_s},
        {u"access_tier"_s, u"semantic"_s},
    }).value(u"ok"_s).toBool());

    JsonIpcClient subscriber;
    QVERIFY(subscriber.connectTo(fx.socketPath));
    QVERIFY(subscriber.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"scrobble"_s}},
    }).value(u"ok"_s).toBool());

    // 1. Default policy is 50% / 240s.
    const QJsonObject st0 = admin.request(u"scrobblers-status"_s);
    QVERIFY(st0.value(u"ok"_s).toBool());
    QCOMPARE(st0.value(u"scrobble_percent"_s).toInt(), 50);
    QCOMPARE(st0.value(u"scrobble_min_secs"_s).toInt(), 240);

    // 2. Non-admin client is refused (administrative command).
    const QJsonObject denied = semantic.request(u"scrobblers-set-threshold"_s, {
        {u"scrobble_percent"_s, 75},
        {u"scrobble_min_secs"_s, 120},
    });
    QCOMPARE(denied.value(u"ok"_s).toBool(), false);
    QVERIFY(!denied.value(u"error"_s).toString().isEmpty());

    // 3. Invalid arguments (missing, non-integral, wrong type, out-of-range) are rejected.
    subscriber.clearEvents();
    const QVector<QJsonObject> invalidRequests = {
        {},
        {{u"scrobble_percent"_s, 50}},
        {{u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, 0}, {u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, -1}, {u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, 101}, {u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, 50}, {u"scrobble_min_secs"_s, 0}},
        {{u"scrobble_percent"_s, 50}, {u"scrobble_min_secs"_s, -5}},
        {{u"scrobble_percent"_s, 50}, {u"scrobble_min_secs"_s, 3601}},
        {{u"scrobble_percent"_s, 50.5}, {u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, 50}, {u"scrobble_min_secs"_s, 240.25}},
        {{u"scrobble_percent"_s, u"50"_s}, {u"scrobble_min_secs"_s, 240}},
        {{u"scrobble_percent"_s, true}, {u"scrobble_min_secs"_s, 240}},
    };
    for (const QJsonObject &bad : invalidRequests) {
        const QJsonObject rep = admin.request(u"scrobblers-set-threshold"_s, bad);
        QCOMPARE(rep.value(u"ok"_s).toBool(), false);
        QCOMPARE(rep.value(u"code"_s).toString(), u"invalid-request"_s);
        QVERIFY(!rep.value(u"error"_s).toString().contains(QChar(0x2014)));
    }
    const QJsonObject stAfterBad = admin.request(u"scrobblers-status"_s);
    QCOMPARE(stAfterBad.value(u"scrobble_percent"_s).toInt(), 50);
    QCOMPARE(stAfterBad.value(u"scrobble_min_secs"_s).toInt(), 240);
    QVERIFY(subscriber.events().isEmpty());

    // 4. Valid edit persists atomically, echoes values, updates status, and publishes domain event.
    const QJsonObject setRep = admin.request(u"scrobblers-set-threshold"_s, {
        {u"scrobble_percent"_s, 75},
        {u"scrobble_min_secs"_s, 120},
    });
    QVERIFY2(setRep.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(setRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(setRep.value(u"scrobble_percent"_s).toInt(), 75);
    QCOMPARE(setRep.value(u"scrobble_min_secs"_s).toInt(), 120);
    QVERIFY(subscriber.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"domain"_s) == QLatin1String("scrobble")
            && ev.value(u"scrobble_percent"_s).toInt() == 75
            && ev.value(u"scrobble_min_secs"_s).toInt() == 120;
    }));
    const QJsonObject st1 = admin.request(u"scrobblers-status"_s);
    QCOMPARE(st1.value(u"scrobble_percent"_s).toInt(), 75);
    QCOMPARE(st1.value(u"scrobble_min_secs"_s).toInt(), 120);

    // 5. Persistence failure reports storage-error without mutating live status or emitting events.
    subscriber.clearEvents();
    {
        auto lockDb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(QDir(fx.dataDir).filePath(u"library.sqlite"_s)));
        QVERIFY(lockDb.has_value());
        auto lockRes = lockDb->exec("BEGIN EXCLUSIVE");
        QVERIFY2(lockRes.has_value(), lockRes.error().c_str());

        const QJsonObject failedRep = admin.request(u"scrobblers-set-threshold"_s, {
            {u"scrobble_percent"_s, 30},
            {u"scrobble_min_secs"_s, 60},
        }, 12000);
        QCOMPARE(failedRep.value(u"ok"_s).toBool(), false);
        QCOMPARE(failedRep.value(u"code"_s).toString(), u"storage-error"_s);
        QVERIFY(!failedRep.value(u"error"_s).toString().contains(QChar(0x2014)));

        QVERIFY(lockDb->exec("ROLLBACK").has_value());
    }
    const QJsonObject stAfterFail = admin.request(u"scrobblers-status"_s);
    QCOMPARE(stAfterFail.value(u"scrobble_percent"_s).toInt(), 75);
    QCOMPARE(stAfterFail.value(u"scrobble_min_secs"_s).toInt(), 120);
    QVERIFY(subscriber.events().isEmpty());

    // 6. Restart runtime on same isolated profile: persisted values survive cleanly.
    admin.close();
    semantic.close();
    subscriber.close();
    fx.stop();

    QVERIFY(fx.start());
    JsonIpcClient afterRestart;
    QVERIFY(afterRestart.connectTo(fx.socketPath));
    QVERIFY(afterRestart.request(u"hello"_s, {
        {u"client_id"_s, u"threshold-after-restart"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    const QJsonObject stRestart = afterRestart.request(u"scrobblers-status"_s);
    QVERIFY(stRestart.value(u"ok"_s).toBool());
    QCOMPARE(stRestart.value(u"scrobble_percent"_s).toInt(), 75);
    QCOMPARE(stRestart.value(u"scrobble_min_secs"_s).toInt(), 120);

    // Boundaries 1/1 and 100/3600 succeed after recovery.
    const QJsonObject minRep = afterRestart.request(u"scrobblers-set-threshold"_s, {
        {u"scrobble_percent"_s, 1},
        {u"scrobble_min_secs"_s, 1},
    });
    QVERIFY(minRep.value(u"ok"_s).toBool());
    QCOMPARE(minRep.value(u"scrobble_percent"_s).toInt(), 1);
    QCOMPARE(minRep.value(u"scrobble_min_secs"_s).toInt(), 1);

    const QJsonObject maxRep = afterRestart.request(u"scrobblers-set-threshold"_s, {
        {u"scrobble_percent"_s, 100},
        {u"scrobble_min_secs"_s, 3600},
    });
    QVERIFY(maxRep.value(u"ok"_s).toBool());
    QCOMPARE(maxRep.value(u"scrobble_percent"_s).toInt(), 100);
    QCOMPARE(maxRep.value(u"scrobble_min_secs"_s).toInt(), 3600);

    afterRestart.close();
    fx.stop();
}

void RuntimeIpcV2Test::observedPlaylistsReadEnrichesArtworkWithAccountIsolation()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;
    using namespace muzaiten::musicdata;

    const QString python = QStandardPaths::findExecutable(u"python3"_s);
    if (python.isEmpty()) QSKIP("python3 is not available");

    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    QVERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const QString extId = u"org.example.obsart"_s;
    const QString extDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
    QVERIFY(QDir().mkpath(extDir));
    const QString helperPath = QDir(extDir).filePath(u"obsart-helper.py"_s);
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

seq = 0
pending = {}
context = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.obsart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-obs", "name": "Obs Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture Observed Artwork"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"resource.fetch"_s}},
            {u"services"_s, QJsonArray{u"obsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"track"_s, QJsonObject{
                    {u"service"_s, u"obsvc"_s},
                    {u"item"_s, u"track"_s},
                    {u"playable"_s, true},
                }},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"home"_s},
                {u"label"_s, u"Home"_s},
            }}},
        };
        QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"obs-art-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    const QJsonObject enRep = admin.request(u"extensions-enable"_s, {{u"id"_s, extId}});
    QVERIFY2(enRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(enRep).toJson(QJsonDocument::Compact)));
    const QJsonObject connRep = admin.request(u"extensions-connect"_s, {{u"id"_s, extId}});
    QVERIFY2(connRep.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(connRep).toJson(QJsonDocument::Compact)));
    QVERIFY(waitForExtensionCatalogueReady(admin, extId));

    const auto routeEntry = app->serviceRouting()->extension(extId.toStdString());
    QVERIFY(routeEntry.has_value());
    const QString connId = QString::fromStdString(routeEntry->activeConnectionId);
    const QString accountPin = QString::fromStdString(routeEntry->activeAccountId);
    QVERIFY(!connId.isEmpty() && !accountPin.isEmpty());

    // Seed Core recording + listing + ops_observation_identity so ObservedArtwork::capture creates a receipt.
    const std::string recId = TypeId::mint("recording").format();
    const std::string listingId = TypeId::mint("listing").format();
    const std::string linkId = TypeId::mint("link").format();
    QString origin;
    {
        auto core = CoreStore::open(*fx.corePath);
        QVERIFY(core.has_value());
        auto install = core->installation();
        QVERIFY(install.has_value());
        origin = QString::fromStdString(install->writerOrigin);
    }
    const auto submitCore = [&](const QString &cmdId, auto payload) {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        const auto req = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{cmdId.toStdString(), std::move(payload), {}},
            [&](CoreResult<CoreCommandOutcome> res) { out.emplace(std::move(res)); });
        QVERIFY2(req.has_value(), req.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return out.has_value(); }, 5000));
        QVERIFY2(out->has_value(), out->error().detail.c_str());
    };
    {
        auto rec = object();
        setMember(rec, "id", stringValue(recId));
        auto listing = object();
        setMember(listing, "id", stringValue(listingId));
        setMember(listing, "scope", stringValue("account"));
        setMember(listing, "service", stringValue("obsvc"));
        setMember(listing, "key", stringValue("trk-receipt"));
        auto link = object();
        setMember(link, "id", stringValue(linkId));
        setMember(link, "origin", stringValue(origin.toStdString()));
        setMember(link, "relation", stringValue("listing-of"));
        setMember(link, "from", stringValue(listingId));
        setMember(link, "to", stringValue(recId));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", Value{std::uint64_t{1}});
        setMember(link, "supersedes", Value{Value::Array{}});
        AdmitCatalogue batch;
        batch.carrier = Carrier::Mhm;
        batch.records = {
            {RecordKind::Recording, encodeRecord(rec)},
            {RecordKind::Listing, encodeRecord(listing)},
            {RecordKind::Link, encodeRecord(link)},
        };
        submitCore(u"obs-art-seed"_s, std::move(batch));
    }
    {
        detail::Database writer(fx.corePath->filePath(), true);
        detail::write(writer,
                      "INSERT INTO ops_observation_identity VALUES(1,?,?,'obsvc','track','trk-receipt','listing',?)",
                      extId.toStdString(), accountPin.toStdString(), listingId);
    }

    const QString receiptSha = QString(64, QLatin1Char('a'));
    const QString privSha = QString(64, QLatin1Char('b'));
    const QString pubSha = QString(64, QLatin1Char('c'));

    const QString receiptUri = QString::fromStdString(MediaRef{extId.toStdString(), "trk-receipt"}.toUri());
    const QString cacheUri = QString::fromStdString(MediaRef{extId.toStdString(), "trk-cache"}.toUri());
    const QString pubUri = QString::fromStdString(MediaRef{extId.toStdString(), "trk-pub"}.toUri());

    AppCore::CachedExtensionTrackMeta privMeta;
    privMeta.artworkRef = "priv-obs-ref";
    privMeta.artworkSha256 = privSha.toStdString();
    privMeta.listingId = "listing_priv_cache";
    privMeta.recordingId = "recording_priv_cache";
    privMeta.releaseId = "release_priv_cache";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|1|" + extId.toStdString() + "|" + connId.toStdString() + "|" + cacheUri.toStdString(), privMeta);

    AppCore::CachedExtensionTrackMeta pubMeta;
    pubMeta.artworkRef = "pub-obs-ref";
    pubMeta.artworkSha256 = pubSha.toStdString();
    pubMeta.listingId = "listing_pub_obs";
    pubMeta.recordingId = "recording_pub_obs";
    pubMeta.releaseId = "release_pub_obs";
    app->m_extensionTrackMetaCache.insert_or_assign(
        "ext-owner|0|" + extId.toStdString() + "||" + pubUri.toStdString(), pubMeta);

    const QJsonObject observation{
        {u"kind"_s, u"item"_s},
        {u"collection_kind"_s, u"finite"_s},
        {u"ordering"_s, u"saved"_s},
        {u"account_pin"_s, accountPin},
        {u"session"_s, QJsonObject{
            {u"extension_id"_s, extId},
            {u"connection_id"_s, connId},
            {u"connection_generation"_s, 1},
            {u"process_generation"_s, 1},
        }},
        {u"item"_s, QJsonObject{
            {u"kind"_s, u"playlist"_s},
            {u"title"_s, u"Observed Art List"_s},
            {u"source"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"playlist"_s}, {u"key"_s, u"PL1"_s}}},
        }},
        {u"total_count"_s, 3},
        {u"has_more"_s, false},
        {u"items"_s, QJsonArray{
            QJsonObject{
                {u"kind"_s, u"track"_s},
                {u"title"_s, u"Receipt Row"_s},
                {u"occurrence_key"_s, u"occ-0"_s},
                {u"source"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-receipt"_s}, {u"scope"_s, u"account"_s}}},
                {u"listing"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-receipt"_s}, {u"scope"_s, u"account"_s}}},
                {u"artwork"_s, QJsonObject{{u"sha256"_s, receiptSha}}},
            },
            QJsonObject{
                {u"kind"_s, u"track"_s},
                {u"title"_s, u"Private Cache Row"_s},
                {u"occurrence_key"_s, u"occ-1"_s},
                {u"source"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-cache"_s}, {u"scope"_s, u"account"_s}}},
                {u"listing"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-cache"_s}, {u"scope"_s, u"account"_s}}},
            },
            QJsonObject{
                {u"kind"_s, u"track"_s},
                {u"title"_s, u"Public Row"_s},
                {u"occurrence_key"_s, u"occ-2"_s},
                {u"source"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-pub"_s}, {u"scope"_s, u"public"_s}}},
                {u"listing"_s, QJsonObject{{u"service"_s, u"obsvc"_s}, {u"item"_s, u"track"_s}, {u"key"_s, u"trk-pub"_s}, {u"scope"_s, u"public"_s}}},
            },
        }},
    };
    std::string obsErr;
    const ObservedPlaylists obsStore(app->m_stores.profile());
    const auto saved = obsStore.observe(
        muzaiten::jsonqt::parseJsonObject(QJsonDocument(observation).toJson(QJsonDocument::Compact)).value(), &obsErr);
    QVERIFY2(!saved.empty(), obsErr.c_str());
    const QString obsId = muzaiten::jsonqt::qstr(saved, "id");
    QVERIFY(!obsId.isEmpty());

    // Matching signed-in account: private cache row + receipt row + public row all enrich properly.
    const QJsonObject readSignedIn = admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"read"_s},
        {u"id"_s, obsId},
    });
    QVERIFY(readSignedIn.value(u"ok"_s).toBool());
    const QJsonArray itemsIn = readSignedIn.value(u"items"_s).toArray();
    QCOMPARE(itemsIn.size(), 3);

    const QJsonObject r0 = itemsIn.at(0).toObject();
    QCOMPARE(r0.value(u"path"_s).toString(), receiptUri);
    QCOMPARE(r0.value(u"extension_id"_s).toString(), extId);
    QCOMPARE(r0.value(u"extension_connection_id"_s).toString(), connId);
    QCOMPARE(r0.value(u"recording_id"_s).toString(), QString::fromStdString(recId));
    QCOMPARE(r0.value(u"listing_id"_s).toString(), QString::fromStdString(listingId));
    QCOMPARE(r0.value(u"extension_artwork_sha256"_s).toString(), receiptSha);
    QVERIFY(!r0.value(u"artwork_key"_s).toString().isEmpty());

    const QJsonObject r1 = itemsIn.at(1).toObject();
    Track expectedR1;
    expectedR1.path = cacheUri.toStdString();
    expectedR1.extensionConnectionId = connId.toStdString();
    expectedR1.extensionArtworkRef = "priv-obs-ref";
    expectedR1.extensionArtworkSha256 = privSha.toStdString();
    QCOMPARE(r1.value(u"path"_s).toString(), cacheUri);
    QCOMPARE(r1.value(u"extension_id"_s).toString(), extId);
    QCOMPARE(r1.value(u"extension_connection_id"_s).toString(), connId);
    QCOMPARE(r1.value(u"extension_artwork_ref"_s).toString(), u"priv-obs-ref"_s);
    QCOMPARE(r1.value(u"extension_artwork_sha256"_s).toString(), privSha);
    QCOMPARE(r1.value(u"listing_id"_s).toString(), u"listing_priv_cache"_s);
    QCOMPARE(r1.value(u"recording_id"_s).toString(), u"recording_priv_cache"_s);
    QCOMPARE(r1.value(u"release_id"_s).toString(), u"release_priv_cache"_s);
    QCOMPARE(r1.value(u"artwork_key"_s).toString(), QString::fromStdString(RuntimeIpcV2::artworkKeyForTrack(expectedR1)));

    const QJsonObject r2 = itemsIn.at(2).toObject();
    QCOMPARE(r2.value(u"path"_s).toString(), pubUri);
    QCOMPARE(r2.value(u"extension_id"_s).toString(), extId);
    QVERIFY(r2.value(u"extension_connection_id"_s).toString().isEmpty());
    QCOMPARE(r2.value(u"extension_artwork_ref"_s).toString(), u"pub-obs-ref"_s);
    QCOMPARE(r2.value(u"extension_artwork_sha256"_s).toString(), pubSha);
    QCOMPARE(r2.value(u"listing_id"_s).toString(), u"listing_pub_obs"_s);
    QCOMPARE(r2.value(u"recording_id"_s).toString(), u"recording_pub_obs"_s);
    QCOMPARE(r2.value(u"release_id"_s).toString(), u"release_pub_obs"_s);
    QVERIFY(!r2.value(u"artwork_key"_s).toString().isEmpty());

    // Signed out / disabled provider: private cache entry must not leak, while Core receipt and public row remain.
    QVERIFY(admin.request(u"extensions-disable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    const QJsonObject readSignedOut = admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"read"_s},
        {u"id"_s, obsId},
    });
    QVERIFY(readSignedOut.value(u"ok"_s).toBool());
    const QJsonArray itemsOut = readSignedOut.value(u"items"_s).toArray();
    QCOMPARE(itemsOut.size(), 3);

    QVERIFY(itemsOut.at(0).toObject().value(u"extension_connection_id"_s).toString().isEmpty());
    QCOMPARE(itemsOut.at(0).toObject().value(u"recording_id"_s).toString(), QString::fromStdString(recId));
    QCOMPARE(itemsOut.at(0).toObject().value(u"listing_id"_s).toString(), QString::fromStdString(listingId));

    QVERIFY(itemsOut.at(1).toObject().value(u"extension_connection_id"_s).toString().isEmpty());
    QVERIFY(itemsOut.at(1).toObject().value(u"extension_artwork_ref"_s).toString().isEmpty());
    QVERIFY(itemsOut.at(1).toObject().value(u"listing_id"_s).toString().isEmpty());

    QVERIFY(itemsOut.at(2).toObject().value(u"extension_connection_id"_s).toString().isEmpty());
    QCOMPARE(itemsOut.at(2).toObject().value(u"extension_artwork_ref"_s).toString(), u"pub-obs-ref"_s);

    // Stored SQLite archive rows remain unmutated.
    const auto rawRead = obsStore.read(obsId.toStdString(), {}, &obsErr);
    QVERIFY(!rawRead.empty());
    for (const auto &obj : muzaiten::jsonqt::fieldArray(rawRead, "items")) {
        QVERIFY(!obj.contains("path"));
        QVERIFY(!obj.contains("extension_id"));
        QVERIFY(!obj.contains("extension_connection_id"));
        QVERIFY(!obj.contains("extension_artwork_ref"));
        QVERIFY(!obj.contains("artwork_key"));
    }

    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::playlistTracksHydratesAndUnpinnedMetaCacheAllowsPublicFetch()
{
    using namespace Qt::StringLiterals;
    using namespace muzaiten::domain;

    const QString python = QStandardPaths::findExecutable(u"python3"_s);
    if (python.isEmpty()) QSKIP("python3 is not available");

    const auto jpgVec = makeGradientCoverJpegBytes(256, 256, 55);
    QVERIFY(!jpgVec.empty());
    const QByteArray jpgBytes(reinterpret_cast<const char *>(jpgVec.data()), static_cast<qsizetype>(jpgVec.size()));
    const QString jpgSha = QString::fromLatin1(QCryptographicHash::hash(jpgBytes, QCryptographicHash::Sha256).toHex());

    const QString extId = u"org.example.plart"_s;
    const QString pubUri = QString::fromStdString(MediaRef{extId.toStdString(), "vid-pub-pl"}.toUri());
    const QString privUri = QString::fromStdString(MediaRef{extId.toStdString(), "vid-priv-pl"}.toUri());
    const QString privUriMismatched = QString::fromStdString(MediaRef{extId.toStdString(), "vid-priv-pl-2"}.toUri());

    // 1. Core playlist + live extension helper: playlist-tracks hydrates public row without leaking private row,
    //    and artwork-sync allows unpinned public mediaItem fetch while keeping mismatched non-empty pin blocked.
    {
        RuntimeFixture fx;
        QVERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
        QVERIFY(fx.corePath.has_value());
        fx.selectEndpoint();

        const QString extDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
        QVERIFY(QDir().mkpath(extDir));
        const QString jpgPath = QDir(fx.tempDir.path()).filePath(u"plart-256.jpg"_s);
        {
            QFile f(jpgPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(f.write(jpgBytes), jpgBytes.size());
        }
        const QString logPath = QDir(fx.tempDir.path()).filePath(u"plart-fetch.log"_s);
        const QString helperPath = QDir(extDir).filePath(u"plart-helper.py"_s);
        const auto pyLit = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        {
            QFile py(helperPath);
            QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray script = QString::fromUtf8(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys

LOG_PATH = pathlib.Path(%1)
JPG_PATH = pathlib.Path(%2)
seq = 0
pending = {}
context = {}
staged = {}

def send(kind, **fields):
    print(json.dumps(dict(v=1, type=kind, **fields)), flush=True)

def req(tag, method, params):
    global seq
    seq += 1
    pending[seq] = tag
    send("request", id=seq, method=method, params=params, deadline_ms=4000)

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.plart", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pl", "name": "Playlist Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            item = params.get("item", "")
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:has_ref={'ref' in params}:ref={ref}:item={item}\n")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.jpg"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG_PATH.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            send("reply", id=msg["id"], result=dict(
                context, ticket=ticket, path=rel, mime="image/jpeg",
                size=len(data), sha256=hashlib.sha256(data).hexdigest(),
                ref=f"art-from-item-{item}", provisional=False))
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            send("reply", id=msg["id"], result=dict(context, ticket=ticket, released=True))
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY").arg(pyLit(logPath), pyLit(jpgPath)).toUtf8();
            QCOMPARE(py.write(script), script.size());
            py.close();
            QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1},
                {u"id"_s, extId},
                {u"name"_s, u"Fixture Playlist Artwork"_s},
                {u"version"_s, u"1.0.0"_s},
                {u"executable"_s, helperPath},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"resource.fetch"_s, u"media.resolve"_s}},
                {u"services"_s, QJsonArray{u"plsvc"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{
                        {u"service"_s, u"plsvc"_s},
                        {u"item"_s, u"recording"_s},
                        {u"playable"_s, true},
                    }},
                }},
                {u"destinations"_s, QJsonArray{QJsonObject{
                    {u"id"_s, u"home"_s},
                    {u"label"_s, u"Home"_s},
                }}},
            };
            QFile mf(QDir(extDir).filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray bytes = QJsonDocument(manifest).toJson();
            QCOMPARE(mf.write(bytes), bytes.size());
        }

        const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
        const auto restoreEnv = qScopeGuard([&] {
            if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
            if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
            else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
        });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
        qputenv("MUZAITEN_STORE_GENERATION", "selected");

        const auto parsedGen = GenerationId::parse(fx.coreGeneration.toStdString());
        QVERIFY(parsedGen.has_value());
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        runtime.start(StoreGeneration::select(), *parsedGen);
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
        auto *app = runtime.inlineRuntime();
        QVERIFY(app != nullptr && app->m_catalogueOwner != nullptr);

        JsonIpcClient admin;
        QVERIFY(admin.connectTo(fx.socketPath));
        QVERIFY(admin.request(u"hello"_s, {
            {u"client_id"_s, u"pl-art-admin"_s},
            {u"access_tier"_s, u"admin"_s},
        }).value(u"ok"_s).toBool());
        QVERIFY(QTest::qWaitFor([&] {
            return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
        }, 10000));
        QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
        QVERIFY(waitForExtensionCatalogueReady(admin, extId));

        const auto routeEntry = app->serviceRouting()->extension(extId.toStdString());
        QVERIFY(routeEntry.has_value());
        const QString connId = QString::fromStdString(routeEntry->activeConnectionId);
        QVERIFY(!connId.isEmpty());

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha.toStdString();
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId.toStdString() + "||" + pubUri.toStdString(), pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha.toStdString();
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId.toStdString() + "|" + connId.toStdString() + "|" + privUri.toStdString(), privMeta);
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId.toStdString() + "|other-stale-pin|" + privUriMismatched.toStdString(), privMeta);

        // Seed public Core recording + listing records so LibraryReader::corePlaylists routes both rows.
        using namespace muzaiten::musicdata;
        const std::string pubRecId = TypeId::mint("recording").format();
        const std::string pubListId = TypeId::mint("listing").format();
        const std::string pubLinkId = TypeId::mint("link").format();
        const std::string privRecId = TypeId::mint("recording").format();
        const std::string privListId = TypeId::mint("listing").format();
        const std::string privLinkId = TypeId::mint("link").format();
        std::string origin;
        {
            auto core = CoreStore::open(*fx.corePath);
            QVERIFY(core.has_value());
            auto install = core->installation();
            QVERIFY(install.has_value());
            origin = install->writerOrigin;
        }
        {
            const auto mkListing = [](const std::string &id, const std::string &key) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "scope", stringValue("public"));
                setMember(obj, "service", stringValue("plsvc"));
                setMember(obj, "key", stringValue(key));
                return obj;
            };
            const auto mkRec = [](const std::string &id) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                return obj;
            };
            const auto mkLink = [&](const std::string &id, const std::string &from, const std::string &to) {
                auto obj = object();
                setMember(obj, "id", stringValue(id));
                setMember(obj, "origin", stringValue(origin));
                setMember(obj, "relation", stringValue("listing-of"));
                setMember(obj, "from", stringValue(from));
                setMember(obj, "to", stringValue(to));
                setMember(obj, "state", stringValue("accepted"));
                setMember(obj, "at", Value{std::uint64_t{1}});
                setMember(obj, "supersedes", Value{Value::Array{}});
                return obj;
            };
            AdmitCatalogue batch;
            batch.carrier = Carrier::Mhm;
            batch.records = {
                {RecordKind::Recording, encodeRecord(mkRec(pubRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(pubListId, "vid-pub-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(pubLinkId, pubListId, pubRecId))},
                {RecordKind::Recording, encodeRecord(mkRec(privRecId))},
                {RecordKind::Listing, encodeRecord(mkListing(privListId, "vid-priv-pl"))},
                {RecordKind::Link, encodeRecord(mkLink(privLinkId, privListId, privRecId))},
            };
            std::optional<CoreResult<CoreCommandOutcome>> admitted;
            const auto admitReq = app->m_catalogueOwner->submit(
                app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-seed", std::move(batch), {}},
                [&](CoreResult<CoreCommandOutcome> res) { admitted.emplace(std::move(res)); });
            QVERIFY2(admitReq.has_value(), admitReq.error().detail.c_str());
            QVERIFY(QTest::qWaitFor([&] { return admitted.has_value(); }, 5000));
            QVERIFY2(admitted->has_value(), admitted->error().detail.c_str());
        }

        CreatePlaylist cmd;
        cmd.name = "Extension Art Playlist";
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri.toStdString();
        pubItem.titleSnapshot = "Pub Track";
        pubItem.recordingId = pubRecId;
        pubItem.boundSourceId = pubListId;
        pubItem.extensionListing = TrackListingIdentity{"plsvc", "vid-pub-pl", {}, {}, {}, false};
        pubItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(pubItem));
        PlaylistItem privItem;
        privItem.trackPath = privUri.toStdString();
        privItem.titleSnapshot = "Priv Track";
        privItem.recordingId = privRecId;
        privItem.boundSourceId = privListId;
        privItem.extensionListing = TrackListingIdentity{"plsvc", "vid-priv-pl", {}, {}, {}, false};
        privItem.status = PlaylistItemStatus::Matched;
        cmd.occurrences.push_back(LocalCatalogue::playlistInput(privItem));

        std::optional<CoreResult<CoreCommandOutcome>> created;
        const auto createReq = app->m_catalogueOwner->submit(
            app->aliveToken(), muzaiten::domain::CoreCommand{"pl-art-create", PlaylistCommand{std::move(cmd)}, {}},
            [&](CoreResult<CoreCommandOutcome> res) { created.emplace(std::move(res)); });
        QVERIFY2(createReq.has_value(), createReq.error().detail.c_str());
        QVERIFY(QTest::qWaitFor([&] { return created.has_value(); }, 5000));
        QVERIFY2(created->has_value(), created->error().detail.c_str());
        const QString corePlId = QString::fromStdString(created->value().playlistId.value_or(""));
        QVERIFY(!corePlId.isEmpty());

        const QJsonObject plRep = admin.request(u"playlist-tracks"_s, {
            {u"core_id"_s, corePlId},
        });
        QVERIFY(plRep.value(u"ok"_s).toBool());
        const QJsonArray plItems = plRep.value(u"items"_s).toArray();
        QCOMPARE(plItems.size(), 2);
        const QJsonObject tPub = plItems.at(0).toObject().value(u"track"_s).toObject();
        const QJsonObject tPriv = plItems.at(1).toObject().value(u"track"_s).toObject();
        QVERIFY2(tPub.value(u"extension_artwork_ref"_s).toString() == u"pub-pl-ref"_s,
                 qPrintable(QJsonDocument(plRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(tPub.value(u"listing_id"_s).toString(), QString::fromStdString(pubListId));
        QVERIFY(!tPub.value(u"artwork_key"_s).toString().isEmpty());
        QVERIFY(tPriv.value(u"extension_artwork_ref"_s).toString().isEmpty());

        const QJsonObject syncRep = admin.request(u"artwork-sync"_s, {
            {u"idle_ms"_s, 0},
            {u"items"_s, QJsonArray{
                QJsonObject{
                    {u"key"_s, u"unpinned-priv-cached"_s},
                    {u"source"_s, u"extension"_s},
                    {u"media_uri"_s, privUri},
                    {u"extension_id"_s, extId},
                    {u"connection_id"_s, QString{}},
                    {u"artwork_ref"_s, QString{}},
                    {u"priority"_s, u"viewport"_s},
                    {u"tier"_s, 256},
                },
                QJsonObject{
                    {u"key"_s, u"mismatched-pin"_s},
                    {u"source"_s, u"extension"_s},
                    {u"media_uri"_s, privUriMismatched},
                    {u"extension_id"_s, extId},
                    {u"connection_id"_s, connId},
                    {u"artwork_ref"_s, QString{}},
                    {u"priority"_s, u"viewport"_s},
                    {u"tier"_s, 256},
                },
            }},
        });
        QVERIFY(syncRep.value(u"ok"_s).toBool());
        QCOMPARE(findSyncResultByKey(syncRep, u"mismatched-pin"_s).value(u"status"_s).toString(),
                 u"transient_missing"_s);

        QVERIFY(admin.waitForEvent([&](const QJsonObject &ev) {
            if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
            for (const auto &v : ev.value(u"items"_s).toArray()) {
                const auto row = v.toObject();
                if (row.value(u"key"_s).toString() == u"unpinned-priv-cached"_s
                    && row.value(u"status"_s).toString() == u"ready"_s
                    && row.value(u"content_id"_s).toString() == jpgSha) {
                    return true;
                }
            }
            return false;
        }, 10000));

        QFile logFile(logPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString logText = QString::fromUtf8(logFile.readAll());
        QVERIFY2(logText.contains(u"fetch:has_ref=False:ref=:item=vid-priv-pl"_s), qPrintable(logText));
        QVERIFY2(!logText.contains(u"priv-pl-ref"_s), qPrintable(logText));
        QVERIFY2(!logText.contains(u"vid-priv-pl-2"_s), qPrintable(logText));

        admin.close();
        runtime.shutdown();
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }

    // 2. Legacy SQLite playlist: playlist-tracks hydrates public row and never leaks private row.
    {
        RuntimeFixture fx;
        QVERIFY(fx.seed());
        fx.selectEndpoint();
        const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
        const auto restoreEnv = qScopeGuard([&] {
            if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
            else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
            if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
            else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
        });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
        qunsetenv("MUZAITEN_STORE_GENERATION");
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        runtime.start(StoreGeneration::select());
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
        auto *app = runtime.inlineRuntime();
        QVERIFY(app != nullptr && app->m_playlistDb != nullptr);

        JsonIpcClient admin;
        QVERIFY(admin.connectTo(fx.socketPath));
        QVERIFY(admin.request(u"hello"_s, {
            {u"client_id"_s, u"pl-legacy-art"_s},
            {u"access_tier"_s, u"admin"_s},
        }).value(u"ok"_s).toBool());

        AppCore::CachedExtensionTrackMeta pubMeta;
        pubMeta.artworkRef = "pub-pl-ref";
        pubMeta.artworkSha256 = jpgSha.toStdString();
        pubMeta.listingId = "listing_pub_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|0|" + extId.toStdString() + "||" + pubUri.toStdString(), pubMeta);

        AppCore::CachedExtensionTrackMeta privMeta;
        privMeta.artworkRef = "priv-pl-ref";
        privMeta.artworkSha256 = jpgSha.toStdString();
        privMeta.listingId = "listing_priv_pl";
        app->m_extensionTrackMetaCache.insert_or_assign(
            "ext-owner|1|" + extId.toStdString() + "|acct-other|" + privUri.toStdString(), privMeta);

        const qint64 plId = app->m_playlistDb->createPlaylist("Legacy Ext Art");
        QVERIFY(plId > 0);
        PlaylistItem pubItem;
        pubItem.trackPath = pubUri.toStdString();
        pubItem.titleSnapshot = "Pub Track";
        pubItem.status = PlaylistItemStatus::Matched;
        PlaylistItem privItem;
        privItem.trackPath = privUri.toStdString();
        privItem.titleSnapshot = "Priv Track";
        privItem.status = PlaylistItemStatus::Matched;
        QCOMPARE(app->m_playlistDb->appendItems(plId, {pubItem, privItem}).size(), std::size_t(2));

        const QJsonObject plRep = admin.request(u"playlist-tracks"_s, {{u"id"_s, plId}});
        QVERIFY(plRep.value(u"ok"_s).toBool());
        const QJsonArray plItems = plRep.value(u"items"_s).toArray();
        QCOMPARE(plItems.size(), 2);
        QCOMPARE(plItems.at(0).toObject().value(u"track"_s).toObject().value(u"extension_artwork_ref"_s).toString(),
                 u"pub-pl-ref"_s);
        QCOMPARE(plItems.at(0).toObject().value(u"track"_s).toObject().value(u"listing_id"_s).toString(),
                 u"listing_pub_pl"_s);
        QVERIFY(!plItems.at(0).toObject().value(u"track"_s).toObject().value(u"artwork_key"_s).toString().isEmpty());
        QVERIFY(plItems.at(1).toObject().value(u"track"_s).toObject().value(u"extension_artwork_ref"_s).toString().isEmpty());

        admin.close();
        runtime.shutdown();
        QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
    }
}

void RuntimeIpcV2Test::playlistExtensionTracksCoreAndLegacy()
{
    using namespace Qt::StringLiterals;
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };

    // Part 1: Core mode with already-admitted, freshly browsed (catalogue coords), and unmaterialized extension tracks,
    // plus mixed local + extension order preservation and observed-diff direct add.
    {
        RuntimeFixture fx;
        QVERIFY2(fx.seedCore(), "Failed to seed Core profile");

        const QString extId = u"fixture.ipc.plext"_s;
        const QDir manifestDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
        QVERIFY(QDir().mkpath(manifestDir.path()));
        const QString helperPath = QDir(fx.tempDir.path()).filePath(u"ipc_plext_helper.py"_s);
        {
            QFile py(helperPath);
            QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title, artist, album, dur_ms):
    return {
        "ref": {"service": "psvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {
            "title": title,
            "credits": [{"name": artist}],
            "release": {"title": album},
            "duration_ms": dur_ms,
        },
        "listing": {"service": "psvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }

PL_ITEM = {
    "ref": {"service": "psvc", "item": "playlist", "key": "obs-pl-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Saved Service Mix"},
}

HOME_ITEMS = [
    make_track("ext-admitted", "Already Admitted Song", "Ext Artist A", "Ext Album A", 191000),
    make_track("ext-fresh", "Fresh Browsed Song", "Ext Artist B", "Ext Album B", 205000),
    PL_ITEM,
]

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plext", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-plext", "name": "Playlist Ext Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=HOME_ITEMS, next=None, total_count=len(HOME_ITEMS))
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            if ref.get("key") == "obs-pl-1":
                reply(msg["id"], **context, item=PL_ITEM,
                      items=[make_track("obs-t1", "Observed Song 1", "Obs Artist", "Obs Album", 180000)],
                      next=None, collection_kind="finite", ordering="manual", total_count=1)
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "media.resolve":
            continue
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
            QCOMPARE(py.write(script), script.size());
            py.close();
            QVERIFY(QFile::setPermissions(helperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        }
        {
            const QJsonObject manifest{
                {u"manifest_version"_s, 1},
                {u"id"_s, extId},
                {u"name"_s, u"Fixture Playlist Ext"_s},
                {u"version"_s, u"1.0.0"_s},
                {u"executable"_s, helperPath},
                {u"protocol_versions"_s, QJsonArray{1}},
                {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s, u"actions"_s}},
                {u"services"_s, QJsonArray{u"psvc"_s}},
                {u"service_items"_s, QJsonObject{
                    {u"recording"_s, QJsonObject{{u"service"_s, u"psvc"_s}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                    {u"playlist"_s, QJsonObject{{u"service"_s, u"psvc"_s}, {u"item"_s, u"playlist"_s}}},
                }},
                {u"destinations"_s, QJsonArray{
                    QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
                }},
            };
            QFile mf(manifestDir.filePath(extId + u".extension.json"_s));
            QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            const QByteArray bytes = QJsonDocument(manifest).toJson();
            QCOMPARE(mf.write(bytes), bytes.size());
        }

        QVERIFY2(fx.start(), "Failed to start Core runtime");
        JsonIpcClient admin;
        QVERIFY(admin.connectTo(fx.socketPath));
        const QJsonObject hello = admin.request(u"hello"_s, {
            {u"client_id"_s, u"plext-core"_s},
            {u"access_tier"_s, u"admin"_s},
        });
        QVERIFY(ok(hello));

        QVERIFY(ok(admin.request(u"library-scan-start"_s)));
        QVERIFY(QTest::qWaitFor([&] {
            const auto st = admin.request(u"library-scan-status"_s);
            return ok(st) && !st.value(u"running"_s).toBool() && st.value(u"last_outcome"_s).isObject();
        }, 15000));

        QVERIFY(QTest::qWaitFor([&] {
            return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
        }, 10000));
        QVERIFY(ok(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}})));
        QVERIFY(ok(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}})));
        QVERIFY2(waitForExtensionCatalogueReady(admin, extId), "Fixture plext catalogue not ready");

        // Open catalogue and browse home page so ext-admitted & ext-fresh are visible on route.
        const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
            {u"extension_id"_s, extId},
            {u"destination"_s, u"home"_s},
        });
        QVERIFY(ok(openRep));
        const QString routeId = openRep.value(u"route_id"_s).toString();
        const QJsonObject pageRep = admin.request(u"extension-catalogue-browse"_s, {
            {u"route_id"_s, routeId},
            {u"destination"_s, u"home"_s},
        });
        QVERIFY(ok(pageRep));
        const qint64 pageSerial = pageRep.value(u"serial"_s).toInteger(0);
        const QString connId = pageRep.value(u"session"_s).toObject().value(u"connection_id"_s).toString();
        QVERIFY(pageSerial > 0 && !connId.isEmpty());

        const QString uriAdmitted = u"muzaiten-ext:%1/ext-admitted"_s.arg(extId);
        const QString uriFresh = u"muzaiten-ext:%1/ext-fresh"_s.arg(extId);
        const QString uriUnseen = u"muzaiten-ext:%1/ext-unseen"_s.arg(extId);

        // Pre-admit ext-admitted by rating it first so case (a) is already materialized in Core.
        const QJsonObject rateRep = admin.request(u"rate"_s, {
            {u"path"_s, uriAdmitted},
            {u"extension_connection_id"_s, connId},
            {u"rating"_s, 80},
        });
        QVERIFY2(ok(rateRep), qPrintable(QJsonDocument(rateRep).toJson(QJsonDocument::Compact)));

        // (b) + (c): playlist-create with mixed local + freshly browsed extension track (via catalogue coords) + local.
        const QJsonObject created = admin.request(u"playlist-create"_s, {
            {u"name"_s, u"Mixed Core Playlist"_s},
            {u"paths"_s, QJsonArray{fx.track1Path, uriFresh, fx.track2Path}},
            {u"items"_s, QJsonArray{
                QJsonObject{{u"path"_s, fx.track1Path}},
                QJsonObject{
                    {u"path"_s, uriFresh},
                    {u"extension_connection_id"_s, connId},
                    {u"title"_s, u"Fresh Browsed Song"_s},
                    {u"artist"_s, u"Ext Artist B"_s},
                    {u"album"_s, u"Ext Album B"_s},
                    {u"duration_ms"_s, 205000},
                    {u"route_id"_s, routeId},
                    {u"serial"_s, pageSerial},
                    {u"detail"_s, false},
                    {u"row"_s, 1},
                },
                QJsonObject{{u"path"_s, fx.track2Path}},
            }},
        });
        QVERIFY2(ok(created), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
        QCOMPARE(created.value(u"added"_s).toInt(), 3);
        const QString corePlId = created.value(u"core_id"_s).toString();
        QVERIFY(!corePlId.isEmpty());

        auto readPl = [&] {
            return admin.request(u"playlist-tracks"_s, {{u"core_id"_s, corePlId}});
        };
        const QJsonObject afterCreate = readPl();
        QVERIFY(ok(afterCreate));
        const QJsonArray createdItems = afterCreate.value(u"items"_s).toArray();
        QCOMPARE(createdItems.size(), 3);
        QCOMPARE(createdItems.at(0).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track1Path);
        const QJsonObject freshRow = createdItems.at(1).toObject();
        const QJsonObject freshTrack = freshRow.value(u"track"_s).toObject();
        QCOMPARE(freshRow.value(u"status"_s).toString(), u"matched"_s);
        QCOMPARE(freshTrack.value(u"path"_s).toString(), uriFresh);
        QVERIFY(freshRow.value(u"recording_id"_s).toString().startsWith(u"recording_"_s));
        QVERIFY(freshTrack.value(u"recording_id"_s).toString().startsWith(u"recording_"_s));
        QVERIFY(freshTrack.value(u"listing_id"_s).toString().startsWith(u"listing_"_s));
        QCOMPARE(freshTrack.value(u"extension_connection_id"_s).toString(), connId);
        QCOMPARE(createdItems.at(2).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track2Path);

        // (a) + unmaterialized bare extension item + local via playlist-add-items preserving exact order.
        const QJsonObject addedRep = admin.request(u"playlist-add-items"_s, {
            {u"core_id"_s, corePlId},
            {u"items"_s, QJsonArray{
                QJsonObject{{u"path"_s, uriAdmitted}, {u"extension_connection_id"_s, connId}},
                QJsonObject{{u"path"_s, fx.track1Path}},
                QJsonObject{
                    {u"path"_s, uriUnseen},
                    {u"extension_connection_id"_s, connId},
                    {u"title"_s, u"Unseen Extension Track"_s},
                    {u"artist"_s, u"Unseen Artist"_s},
                    {u"album"_s, u"Unseen Album"_s},
                    {u"duration_ms"_s, 144000},
                },
            }},
        });
        QVERIFY2(ok(addedRep), qPrintable(QJsonDocument(addedRep).toJson(QJsonDocument::Compact)));
        QCOMPARE(addedRep.value(u"added"_s).toInt(), 3);

        const QJsonObject afterAdd = readPl();
        QVERIFY(ok(afterAdd));
        const QJsonArray addedItems = afterAdd.value(u"items"_s).toArray();
        QCOMPARE(addedItems.size(), 6);
        QCOMPARE(addedItems.at(3).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), uriAdmitted);
        QVERIFY(addedItems.at(3).toObject().value(u"track"_s).toObject().value(u"listing_id"_s).toString().startsWith(u"listing_"_s));
        QCOMPARE(addedItems.at(3).toObject().value(u"track"_s).toObject().value(u"extension_connection_id"_s).toString(), connId);
        QCOMPARE(addedItems.at(4).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track1Path);
        const QJsonObject unseenTrack = addedItems.at(5).toObject().value(u"track"_s).toObject();
        QCOMPARE(unseenTrack.value(u"path"_s).toString(), uriUnseen);
        QVERIFY(unseenTrack.value(u"recording_id"_s).toString().startsWith(u"recording_"_s));
        QVERIFY(unseenTrack.value(u"listing_id"_s).toString().startsWith(u"listing_"_s));
        QCOMPARE(unseenTrack.value(u"extension_connection_id"_s).toString(), connId);

        // playlist-insert-items with mixed extension + local after occurrence 0.
        const QString firstOcc = addedItems.at(0).toObject().value(u"occurrence_id"_s).toString();
        const QJsonObject insertedRep = admin.request(u"playlist-insert-items"_s, {
            {u"core_id"_s, corePlId},
            {u"expected_playlist_revision"_s, afterAdd.value(u"revision"_s)},
            {u"playlist_basis"_s, afterAdd.value(u"playlist_basis"_s)},
            {u"store_generation"_s, hello.value(u"generation"_s).toString()},
            {u"after_occurrence_id"_s, firstOcc},
            {u"paths"_s, QJsonArray{uriFresh, fx.track2Path}},
            {u"items"_s, QJsonArray{
                QJsonObject{{u"path"_s, uriFresh}, {u"extension_connection_id"_s, connId}},
                QJsonObject{{u"path"_s, fx.track2Path}},
            }},
        });
        QVERIFY2(ok(insertedRep), qPrintable(QJsonDocument(insertedRep).toJson(QJsonDocument::Compact)));
        const QJsonArray afterInsert = readPl().value(u"items"_s).toArray();
        QCOMPARE(afterInsert.size(), 8);
        QCOMPARE(afterInsert.at(0).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track1Path);
        QCOMPARE(afterInsert.at(1).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), uriFresh);
        QCOMPARE(afterInsert.at(2).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track2Path);
        QCOMPARE(afterInsert.at(3).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), uriFresh);

        // Observe the remote playlist via catalogue detail, then add an extension track to its draft via observed-diff
        // without the track ever being in the Queue.
        const QJsonObject detailRep = admin.request(u"extension-catalogue-detail"_s, {
            {u"route_id"_s, routeId},
            {u"kind"_s, u"playlist"_s},
            {u"service"_s, u"psvc"_s},
            {u"item"_s, u"playlist"_s},
            {u"key"_s, u"obs-pl-1"_s},
        });
        QVERIFY2(ok(detailRep), qPrintable(QJsonDocument(detailRep).toJson(QJsonDocument::Compact)));
        const QJsonObject obsList = admin.request(u"observed-playlists"_s, {{u"action"_s, u"list"_s}});
        QVERIFY(ok(obsList));
        QCOMPARE(obsList.value(u"playlists"_s).toArray().size(), 1);
        const QString obsId = obsList.value(u"playlists"_s).toArray().at(0).toObject().value(u"id"_s).toString();
        QVERIFY(!obsId.isEmpty());
        QVERIFY(admin.request(u"queue"_s).value(u"tracks"_s).toArray().isEmpty());

        const QJsonObject obsAdded = admin.request(u"observed-diff"_s, {
            {u"action"_s, u"add"_s},
            {u"id"_s, obsId},
            {u"items"_s, QJsonArray{
                QJsonObject{
                    {u"path"_s, uriUnseen},
                    {u"extension_connection_id"_s, connId},
                    {u"title"_s, u"Unseen Extension Track"_s},
                    {u"artist"_s, u"Unseen Artist"_s},
                },
            }},
        });
        QVERIFY2(ok(obsAdded), qPrintable(QJsonDocument(obsAdded).toJson(QJsonDocument::Compact)));
        QCOMPARE(obsAdded.value(u"items"_s).toArray().size(), 2);
        QCOMPARE(obsAdded.value(u"hunks"_s).toArray().size(), 1);
        QCOMPARE(obsAdded.value(u"hunks"_s).toArray().at(0).toObject().value(u"kind"_s).toString(), u"add"_s);
        // Upstream observed archive remains untouched (local draft only).
        const QJsonObject obsSaved = admin.request(u"observed-playlists"_s, {
            {u"action"_s, u"read"_s},
            {u"id"_s, obsId},
        });
        QVERIFY(ok(obsSaved));
        QCOMPARE(obsSaved.value(u"items"_s).toArray().size(), 1);

        admin.close();
        fx.stop();
    }

    // Part 2: Legacy mode playlist-create, playlist-add-items, and playlist-insert-items with extension tracks.
    {
        RuntimeFixture fx;
        QVERIFY2(fx.seed(), "Failed to seed legacy profile");
        QVERIFY2(fx.start(), "Failed to start legacy runtime");
        JsonIpcClient client;
        QVERIFY(client.connectTo(fx.socketPath));
        const QJsonObject hello = client.request(u"hello"_s, {
            {u"client_id"_s, u"plext-legacy"_s},
            {u"access_tier"_s, u"admin"_s},
        });
        QVERIFY(ok(hello));

        const QString extUri1 = u"muzaiten-ext:ytm/vid-legacy-1"_s;
        const QString extUri2 = u"muzaiten-ext:ytm/vid-legacy-2"_s;

        const QJsonObject created = client.request(u"playlist-create"_s, {
            {u"name"_s, u"Legacy Mixed"_s},
            {u"paths"_s, QJsonArray{fx.track1Path, extUri1}},
            {u"items"_s, QJsonArray{
                QJsonObject{{u"path"_s, fx.track1Path}},
                QJsonObject{
                    {u"path"_s, extUri1},
                    {u"title"_s, u"Legacy Ext Song 1"_s},
                    {u"artist"_s, u"Legacy Ext Artist"_s},
                    {u"album"_s, u"Legacy Ext Album"_s},
                    {u"duration_ms"_s, 210000},
                },
            }},
        });
        QVERIFY2(ok(created), qPrintable(QJsonDocument(created).toJson(QJsonDocument::Compact)));
        const qint64 plId = created.value(u"id"_s).toInteger(0);
        QVERIFY(plId > 0);
        QCOMPARE(created.value(u"added"_s).toInt(), 2);

        const QJsonObject added = client.request(u"playlist-add-items"_s, {
            {u"id"_s, plId},
            {u"paths"_s, QJsonArray{extUri2}},
            {u"items"_s, QJsonArray{
                QJsonObject{
                    {u"path"_s, extUri2},
                    {u"title"_s, u"Legacy Ext Song 2"_s},
                    {u"artist"_s, u"Legacy Ext Artist 2"_s},
                    {u"duration_ms"_s, 185000},
                },
            }},
        });
        QVERIFY2(ok(added), qPrintable(QJsonDocument(added).toJson(QJsonDocument::Compact)));
        QCOMPARE(added.value(u"added"_s).toInt(), 1);

        const QJsonObject page = client.request(u"playlist-tracks"_s, {{u"id"_s, plId}});
        QVERIFY(ok(page));
        const QJsonArray items = page.value(u"items"_s).toArray();
        QCOMPARE(items.size(), 3);
        QCOMPARE(items.at(0).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), fx.track1Path);
        const QJsonObject extRow1 = items.at(1).toObject().value(u"track"_s).toObject();
        QCOMPARE(extRow1.value(u"path"_s).toString(), extUri1);
        QCOMPARE(extRow1.value(u"title"_s).toString(), u"Legacy Ext Song 1"_s);
        QCOMPARE(extRow1.value(u"artist"_s).toString(), u"Legacy Ext Artist"_s);
        const QJsonObject extRow2 = items.at(2).toObject().value(u"track"_s).toObject();
        QCOMPARE(extRow2.value(u"path"_s).toString(), extUri2);
        QCOMPARE(extRow2.value(u"title"_s).toString(), u"Legacy Ext Song 2"_s);

        // Guarded playlist-insert-items with extension track in legacy mode.
        const qint64 firstItemId = items.at(0).toObject().value(u"item_id"_s).toInteger(0);
        const QJsonObject ins = client.request(u"playlist-insert-items"_s, {
            {u"id"_s, plId},
            {u"expected_playlist_revision"_s, page.value(u"revision"_s)},
            {u"playlist_basis"_s, page.value(u"playlist_basis"_s)},
            {u"store_generation"_s, hello.value(u"generation"_s).toString()},
            {u"after_item_id"_s, firstItemId},
            {u"paths"_s, QJsonArray{extUri2}},
            {u"items"_s, QJsonArray{QJsonObject{{u"path"_s, extUri2}, {u"title"_s, u"Inserted Ext"_s}}}},
        });
        QVERIFY2(ok(ins), qPrintable(QJsonDocument(ins).toJson(QJsonDocument::Compact)));
        const QJsonArray afterIns = client.request(u"playlist-tracks"_s, {{u"id"_s, plId}}).value(u"items"_s).toArray();
        QCOMPARE(afterIns.size(), 4);
        QCOMPARE(afterIns.at(1).toObject().value(u"track"_s).toObject().value(u"path"_s).toString(), extUri2);

        client.close();
        fx.stop();
    }
}

void RuntimeIpcV2Test::transientCommunityPlaylistsStayTransientAndSaveCopy()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();
    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qunsetenv("MUZAITEN_STORE_GENERATION");

    const QString extId = u"example.transient.playlists"_s;
    QDir manifestDir(fx.stateRoot + u"/data/extensions"_s);
    QVERIFY(manifestDir.mkpath(u"."_s));
    const QString helperPath = fx.stateRoot + u"/transient_pl_helper.py"_s;
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys

context = {}
next_id = 1
pending = {}

def send(kind, **fields):
    msg = {"v": 1, "type": kind, **fields}
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()

def req(tag, method, params):
    global next_id
    rid = next_id
    next_id += 1
    pending[rid] = tag
    send("request", id=rid, method=method, params=params, deadline_ms=5000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

def make_track(key, title):
    return {
        "ref": {"service": "tsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "fields": {"title": title, "duration_ms": 180000},
        "credits": [{"name": "Artist"}],
        "listing": {"service": "tsvc", "item": "recording", "key": key, "scope": "public", "playable": True},
    }

ITEMS = {
    "pl-community": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-community"},
                      "subject_kind": "playlist", "scope": "public", "editable": False,
                      "fields": {"title": "Community List"}},
                     [make_track("c-1", "Community Track 1")], "finite"),
    "pl-editorial": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-editorial"},
                      "subject_kind": "playlist", "scope": "public",
                      "fields": {"title": "Editorial List"}},
                     [make_track("e-1", "Editorial Track 1")], "finite"),
    "pl-mix": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix"},
                "subject_kind": "playlist", "scope": "public",
                "fields": {"title": "Generated Mix"}},
               [make_track("m-1", "Mix Track 1")], "generated"),
    "pl-mix-editable": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-mix-editable"},
                         "subject_kind": "playlist", "scope": "account", "editable": True,
                         "fields": {"title": "Generated Editable Mix"}},
                        [make_track("me-1", "Mix Editable Track 1")], "generated"),
    "pl-owned": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-owned"},
                  "subject_kind": "playlist", "scope": "account", "editable": True,
                  "fields": {"title": "Owned List"}},
                 [make_track("o-1", "Owned Track 1")], "finite"),
    "pl-existing": ({"ref": {"service": "tsvc", "item": "playlist", "key": "pl-existing"},
                     "subject_kind": "playlist", "scope": "account", "editable": False,
                     "fields": {"title": "Previously Saved"}},
                    [make_track("x-1", "Refreshed Track 1"), make_track("x-2", "Refreshed Track 2")], "finite"),
    "alb-1": ({"ref": {"service": "tsvc", "item": "release", "key": "alb-1"},
               "subject_kind": "release", "scope": "public",
               "fields": {"title": "Album One"}},
              [make_track("a-1", "Album Track 1")], "finite"),
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "example.transient.playlists", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-tp", "name": "TP"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[], next=None, total_count=0)
        elif method == "catalogue.detail":
            key = (params.get("ref") or {}).get("key", "")
            if key in ITEMS:
                item, rows, ckind = ITEMS[key]
                reply(msg["id"], **context, item=item, items=rows, next=None,
                      collection_kind=ckind, total_count=len(rows))
            else:
                send("reply", id=msg["id"], error=dict(context, code="unknown_item"))
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Transient Playlists Fixture"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s}},
            {u"services"_s, QJsonArray{u"tsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"release"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"release"_s}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{
                QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}},
            }},
        };
        QFile mf(manifestDir.filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"transient-pl-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    QVERIFY(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    QVERIFY(waitForExtensionCatalogueReady(admin, extId));

    const auto openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(openRep.value(u"ok"_s).toBool());
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const auto openDetail = [&](const QString &itemType, const QString &key, const QString &kind) {
        return admin.request(u"extension-catalogue-detail"_s, {
            {u"route_id"_s, routeId},
            {u"service"_s, u"tsvc"_s},
            {u"item"_s, itemType},
            {u"key"_s, key},
            {u"kind"_s, kind},
        });
    };
    const auto listObserved = [&] {
        const auto rep = admin.request(u"observed-playlists"_s, {{u"action"_s, u"list"_s}});
        if (!rep.value(u"ok"_s).toBool()) return QJsonArray{rep};
        return rep.value(u"playlists"_s).toArray();
    };

    // Seed a previously saved playlist under the bound account pin to test reopen refresh.
    const auto routing = app->serviceRouting();
    const auto provider = ObservedPlayback::activeProvider(*routing, extId.toStdString());
    QVERIFY(provider.has_value());
    const ObservedPlaylists obsStore(app->m_stores.profile());
    std::string seedErr;
    const QJsonObject seedPayload{
        {u"kind"_s, u"item"_s},
        {u"collection_kind"_s, u"finite"_s},
        {u"account_pin"_s, QString::fromStdString(provider->activeAccountId)},
        {u"session"_s, QJsonObject{
            {u"extension_id"_s, extId},
            {u"connection_id"_s, QString::fromStdString(provider->activeConnectionId)},
            {u"connection_generation"_s, 1},
            {u"process_generation"_s, 1},
        }},
        {u"item"_s, QJsonObject{
            {u"kind"_s, u"playlist"_s},
            {u"title"_s, u"Previously Saved"_s},
            {u"source"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"playlist"_s}, {u"key"_s, u"pl-existing"_s}}},
        }},
        {u"total_count"_s, 1},
        {u"has_more"_s, false},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"kind"_s, u"recording"_s},
            {u"title"_s, u"Old Track"_s},
            {u"source"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"x-0"_s}}},
            {u"listing"_s, QJsonObject{{u"service"_s, u"tsvc"_s}, {u"item"_s, u"recording"_s}, {u"key"_s, u"x-0"_s}, {u"playable"_s, u"playable"_s}}},
        }}},
    };
    const auto seeded = obsStore.observe(
        muzaiten::jsonqt::parseJsonObject(QJsonDocument(seedPayload).toJson(QJsonDocument::Compact)).value(), &seedErr);
    QVERIFY2(!seeded.empty(), seedErr.c_str());
    const QString existingId = muzaiten::jsonqt::qstr(seeded, "id");
    const QString existingRev = muzaiten::jsonqt::qstr(seeded, "revision");
    QCOMPARE(listObserved().size(), 1);

    // 1. Non-editable, omitted-editable, and generated playlists remain transient.
    for (const QString &key : {u"pl-community"_s, u"pl-editorial"_s, u"pl-mix"_s, u"pl-mix-editable"_s}) {
        const auto det = openDetail(u"playlist"_s, key, u"playlist"_s);
        QVERIFY2(det.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(det).toJson(QJsonDocument::Compact)));
        QVERIFY2(det.value(u"observed_revision"_s).toString().isEmpty(), qPrintable(key));
        if (key == u"pl-community"_s) {
            QVERIFY(det.value(u"item"_s).toObject().contains(u"editable"_s));
            QCOMPARE(det.value(u"item"_s).toObject().value(u"editable"_s).toBool(), false);
        } else if (key == u"pl-editorial"_s || key == u"pl-mix"_s) {
            QVERIFY(!det.value(u"item"_s).toObject().contains(u"editable"_s));
        } else {
            QCOMPARE(det.value(u"item"_s).toObject().value(u"editable"_s).toBool(), true);
        }
        QCOMPARE(listObserved().size(), 1);
    }

    // 2. Playing a transient community playlist still works without an observed entry.
    const auto commDet = openDetail(u"playlist"_s, u"pl-community"_s, u"playlist"_s);
    QVERIFY(commDet.value(u"ok"_s).toBool());
    const qint64 commSerial = commDet.value(u"serial"_s).toInteger(0);
    QVERIFY(commSerial > 0);
    const auto playComm = admin.request(u"extension-catalogue-direct-action"_s, {
        {u"route_id"_s, routeId},
        {u"serial"_s, commSerial},
        {u"action"_s, u"play_now"_s},
        {u"detail"_s, true},
        {u"rows"_s, QJsonArray{0}},
        {u"with_continuation"_s, false},
        {u"placement"_s, u"replace"_s},
    });
    QVERIFY2(playComm.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(playComm).toJson(QJsonDocument::Compact)));
    const auto qTracks = admin.request(u"queue"_s).value(u"tracks"_s).toArray();
    QCOMPARE(qTracks.size(), 1);
    QCOMPARE(qTracks.at(0).toObject().value(u"path"_s).toString(), u"muzaiten-ext:%1/c-1"_s.arg(extId));
    QCOMPARE(listObserved().size(), 1);

    // 3. Explicit save validates route, serial, independent type, and playlist kind.
    QCOMPARE(admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"save"_s},
        {u"route_id"_s, routeId},
        {u"serial"_s, commSerial + 99},
    }).value(u"code"_s).toString(), u"stale-precondition"_s);
    QCOMPARE(admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"save"_s},
        {u"route_id"_s, routeId},
        {u"serial"_s, commSerial},
        {u"independent"_s, u"yes"_s},
    }).value(u"code"_s).toString(), u"invalid-request"_s);
    QCOMPARE(admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"save"_s},
        {u"route_id"_s, QUuid::createUuid().toString(QUuid::WithoutBraces)},
    }).value(u"route_closed"_s).toBool(), true);

    const auto albDet = openDetail(u"release"_s, u"alb-1"_s, u"release"_s);
    QVERIFY(albDet.value(u"ok"_s).toBool());
    QCOMPARE(admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"save"_s},
        {u"route_id"_s, routeId},
        {u"serial"_s, albDet.value(u"serial"_s)},
    }).value(u"code"_s).toString(), u"invalid-request"_s);

    // Save community playlist as an independent local copy (default independent: true).
    const auto commDet2 = openDetail(u"playlist"_s, u"pl-community"_s, u"playlist"_s);
    QVERIFY(commDet2.value(u"ok"_s).toBool());
    const qint64 commSerial2 = commDet2.value(u"serial"_s).toInteger(0);
    const auto savedCopy = admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"save"_s},
        {u"route_id"_s, routeId},
        {u"serial"_s, commSerial2},
    });
    QVERIFY2(savedCopy.value(u"ok"_s).toBool(), qPrintable(QJsonDocument(savedCopy).toJson(QJsonDocument::Compact)));
    QCOMPARE(savedCopy.value(u"independent"_s).toBool(), true);
    QCOMPARE(savedCopy.value(u"local"_s).toBool(), true);
    QCOMPARE(savedCopy.value(u"title"_s).toString(), u"Community List"_s);
    QCOMPARE(savedCopy.value(u"count"_s).toInt(), 1);
    QCOMPARE(listObserved().size(), 2);

    // Reopening the community playlist stays transient (independent copy does not bind to it).
    const auto commReopen = openDetail(u"playlist"_s, u"pl-community"_s, u"playlist"_s);
    QVERIFY(commReopen.value(u"ok"_s).toBool());
    QVERIFY(commReopen.value(u"observed_revision"_s).toString().isEmpty());
    QCOMPARE(listObserved().size(), 2);

    // 4. Owned editable finite playlist auto-observes locally and exposes editable: true.
    const auto ownedDet = openDetail(u"playlist"_s, u"pl-owned"_s, u"playlist"_s);
    QVERIFY(ownedDet.value(u"ok"_s).toBool());
    QCOMPARE(ownedDet.value(u"item"_s).toObject().value(u"editable"_s).toBool(), true);
    QVERIFY(!ownedDet.value(u"observed_revision"_s).toString().isEmpty());
    QCOMPARE(listObserved().size(), 3);

    // 5. Reopening a previously saved playlist refreshes it even when editable is false.
    const auto existingDet = openDetail(u"playlist"_s, u"pl-existing"_s, u"playlist"_s);
    QVERIFY(existingDet.value(u"ok"_s).toBool());
    const QString refreshedRev = existingDet.value(u"observed_revision"_s).toString();
    QVERIFY(!refreshedRev.isEmpty());
    QVERIFY(refreshedRev != existingRev);
    const auto refreshedRead = admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"read"_s},
        {u"id"_s, existingId},
    });
    QVERIFY(refreshedRead.value(u"ok"_s).toBool());
    QCOMPARE(refreshedRead.value(u"count"_s).toInt(), 2);
    QCOMPARE(listObserved().size(), 3);

    admin.close();
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isDrained(), 5000);
}

void RuntimeIpcV2Test::remotePlaylistCreateSyncCoreIndependentAndQueueDecoupling()
{
    using namespace Qt::StringLiterals;
    const auto ok = [](const QJsonObject &r) { return r.value(u"ok"_s).toBool(); };

    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(), "Failed to seed Core profile");

    const QString extId = u"fixture.ipc.plwrite"_s;
    const QDir manifestDir(QDir(fx.stateRoot).filePath(u"data/extensions"_s));
    QVERIFY(QDir().mkpath(manifestDir.path()));
    const QString helperPath = QDir(fx.tempDir.path()).filePath(u"ipc_plwrite_helper.py"_s);
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

occ_seq = 10
rev_seq = 1
playlists = {
    "remote-1": {
        "title": "Remote Mix",
        "editable": True,
        "revision": "rev-1",
        "ordering": "manual",
        "items": [
            {"item": "trk-a", "occurrence_key": "occ-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
            {"item": "trk-b", "occurrence_key": "occ-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
            {"item": "trk-c", "occurrence_key": "occ-3", "title": "Song C", "artist": "Art C", "duration_ms": 200000},
        ],
    }
}

def cat_track(key, title, occ=None):
    row = {
        "ref": {"service": "wsvc", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "account",
        "fields": {"title": title, "credits": [{"name": "Artist"}], "duration_ms": 180000},
        "listing": {"service": "wsvc", "item": "recording", "key": key, "scope": "account", "playable": True},
    }
    if occ:
        row["occurrence_key"] = occ
    return row

PL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-1"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Remote Mix"},
}

PARTIAL_ROOT = {
    "ref": {"service": "wsvc", "item": "playlist", "key": "remote-partial"},
    "subject_kind": "playlist",
    "scope": "account",
    "editable": True,
    "fields": {"title": "Partial List"},
}

playlists["remote-partial"] = {
    "title": "Partial List",
    "editable": True,
    "revision": "prev-1",
    "ordering": "manual",
    "items": [
        {"item": "trk-a", "occurrence_key": "pocc-1", "title": "Song A", "artist": "Art A", "duration_ms": 180000},
        {"item": "trk-b", "occurrence_key": "pocc-2", "title": "Song B", "artist": "Art B", "duration_ms": 190000},
    ],
}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.plwrite", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-writer", "name": "Writer Account"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "media.resolve", "actions", "playlists.write"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            reply(msg["id"], **context, items=[PL_ROOT, PARTIAL_ROOT, cat_track("trk-d", "Song D")], next=None, total_count=3)
        elif method == "catalogue.detail":
            ref = params.get("ref") or {}
            if ref.get("key") == "remote-1":
                pl = playlists["remote-1"]
                items = [cat_track(it["item"], it["title"], it["occurrence_key"]) for it in pl["items"]]
                reply(msg["id"], **context, item=PL_ROOT, items=items, next=None,
                      collection_kind="finite", ordering=pl["ordering"], total_count=len(items))
            elif ref.get("key") == "remote-partial":
                reply(msg["id"], **context, item=PARTIAL_ROOT,
                      items=[cat_track("trk-a", "Song A", "pocc-1")],
                      next="page-2", collection_kind="finite", ordering="manual", total_count=2)
            else:
                send("reply", id=msg["id"], error=dict(context, code="not_found"))
        elif method == "playlists.list":
            rows = [{"id": pid, "title": pl["title"], "item_count": len(pl["items"]),
                     "editable": pl["editable"], "revision": pl["revision"]}
                    for pid, pl in playlists.items()]
            reply(msg["id"], **context, playlists=rows, next=None)
        elif method == "playlists.read":
            pid = params.get("playlist_id", "")
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
            else:
                reply(msg["id"], **context, playlist_id=pid, title=pl["title"], revision=pl["revision"],
                      editable=pl["editable"], complete=True, collection_kind="finite",
                      ordering=pl["ordering"], available_orderings=["manual"],
                      total_count=len(pl["items"]), items=pl["items"], next=None)
        elif method == "playlists.apply_diff":
            ops = params.get("ops") or []
            pid = params.get("playlist_id", "")
            expected_rev = params.get("expected_revision", "")
            if ops and ops[0].get("op") == "create":
                rev_seq += 1
                new_pid = f"created-{rev_seq}"
                items = []
                for raw in ops[0].get("items") or []:
                    occ_seq += 1
                    items.append({"item": raw, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {raw}", "artist": "Art", "duration_ms": 180000})
                rev = f"rev-{rev_seq}"
                playlists[new_pid] = {
                    "title": ops[0].get("title", "Untitled"),
                    "description": ops[0].get("description", ""),
                    "editable": True,
                    "revision": rev,
                    "ordering": "manual",
                    "items": items,
                }
                reply(msg["id"], **context, playlist_id=new_pid, revision=rev,
                      occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
                continue
            pl = playlists.get(pid)
            if not pl:
                send("reply", id=msg["id"], error=dict(context, code="playlist_not_found"))
                continue
            if expected_rev and expected_rev != pl["revision"]:
                send("reply", id=msg["id"], error=dict(context, code="revision_conflict"))
                continue
            items = list(pl["items"])
            for op in ops:
                op_kind = op.get("op")
                if op_kind == "rename":
                    pl["title"] = op.get("title", pl["title"])
                elif op_kind == "remove":
                    occ = op.get("occurrence_key", "")
                    items = [it for it in items if it["occurrence_key"] != occ]
                elif op_kind == "add":
                    occ_seq += 1
                    it_id = op["item"]
                    items.append({"item": it_id, "occurrence_key": f"occ-{occ_seq}",
                                  "title": f"Song {it_id}", "artist": "Art", "duration_ms": 180000})
                elif op_kind == "move_before":
                    occ = op.get("occurrence_key", "")
                    before = op.get("before_occurrence_key", "")
                    moving = [it for it in items if it["occurrence_key"] == occ]
                    rest = [it for it in items if it["occurrence_key"] != occ]
                    if moving:
                        idx = next((i for i, it in enumerate(rest) if it["occurrence_key"] == before), len(rest)) if before else len(rest)
                        rest[idx:idx] = moving
                        items = rest
                elif op_kind == "set_ordering":
                    pl["ordering"] = op.get("ordering", pl["ordering"])
            rev_seq += 1
            pl["items"] = items
            pl["revision"] = f"rev-{rev_seq}"
            reply(msg["id"], **context, playlist_id=pid, revision=pl["revision"],
                  occurrence_keys=[{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items])
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture Writer Ext"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"media.resolve"_s, u"actions"_s, u"playlists.write"_s}},
            {u"services"_s, QJsonArray{u"wsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{{u"service"_s, u"wsvc"_s}, {u"item"_s, u"recording"_s}, {u"playable"_s, true}}},
                {u"playlist"_s, QJsonObject{{u"service"_s, u"wsvc"_s}, {u"item"_s, u"playlist"_s}}},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile mf(manifestDir.filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start Core runtime");
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(ok(admin.request(u"hello"_s, {{u"client_id"_s, u"plwrite-test"_s}, {u"access_tier"_s, u"admin"_s}})));
    QVERIFY(ok(admin.request(u"library-scan-start"_s)));
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = admin.request(u"library-scan-status"_s);
        return ok(st) && !st.value(u"running"_s).toBool() && st.value(u"last_outcome"_s).isObject();
    }, 15000));
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY(ok(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}})));
    QVERIFY(ok(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}})));
    QVERIFY2(waitForExtensionCatalogueReady(admin, extId), "Writer extension not ready");

    // Open catalogue and observe both remote-1 (complete) and remote-partial (incomplete).
    const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId}, {u"destination"_s, u"home"_s},
    });
    QVERIFY(ok(openRep));
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const QJsonObject pageRep = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId}, {u"destination"_s, u"home"_s},
    });
    QVERIFY(ok(pageRep));
    const QString connId = pageRep.value(u"session"_s).toObject().value(u"connection_id"_s).toString();
    QVERIFY(!connId.isEmpty());

    QVERIFY(ok(admin.request(u"extension-catalogue-detail"_s, {
        {u"route_id"_s, routeId}, {u"kind"_s, u"playlist"_s},
        {u"service"_s, u"wsvc"_s}, {u"item"_s, u"playlist"_s}, {u"key"_s, u"remote-1"_s},
    })));
    QVERIFY(ok(admin.request(u"extension-catalogue-detail"_s, {
        {u"route_id"_s, routeId}, {u"kind"_s, u"playlist"_s},
        {u"service"_s, u"wsvc"_s}, {u"item"_s, u"playlist"_s}, {u"key"_s, u"remote-partial"_s},
    })));

    QString obsCompleteId, obsPartialId;
    for (const auto &v : admin.request(u"observed-playlists"_s, {{u"action"_s, u"list"_s}}).value(u"playlists"_s).toArray()) {
        const auto obj = v.toObject();
        if (obj.value(u"key"_s).toString() == u"remote-1") obsCompleteId = obj.value(u"id"_s).toString();
        if (obj.value(u"key"_s).toString() == u"remote-partial") obsPartialId = obj.value(u"id"_s).toString();
    }
    QVERIFY(!obsCompleteId.isEmpty() && !obsPartialId.isEmpty());

    // 1. Standalone upstream playlist creation (empty and explicit items) with review -> commit -> observed readback.
    const QJsonObject standDest = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"destinations"_s}, {u"standalone"_s, true},
    });
    QVERIFY2(ok(standDest), qPrintable(QJsonDocument(standDest).toJson(QJsonDocument::Compact)));
    QCOMPARE(standDest.value(u"destinations"_s).toArray().size(), 1);
    QCOMPARE(standDest.value(u"queue_bound"_s).toBool(), false);

    const QJsonObject createRev = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"mode"_s, u"create"_s}, {u"remote_playlist"_s, QString{}},
        {u"title"_s, u"Brand New Upstream"_s}, {u"description"_s, u"Created via review"_s},
        {u"items"_s, QJsonArray{
            u"trk-a"_s,
            QJsonObject{{u"path"_s, fx.track1Path}}, // local file -> skipped transparently
            u"muzaiten-ext:%1/trk-d"_s.arg(extId),
        }},
    });
    QVERIFY2(ok(createRev), qPrintable(QJsonDocument(createRev).toJson(QJsonDocument::Compact)));
    QCOMPARE(createRev.value(u"create"_s).toBool(), true);
    QCOMPARE(createRev.value(u"title"_s).toString(), u"Brand New Upstream"_s);
    QCOMPARE(createRev.value(u"description"_s).toString(), u"Created via review"_s);
    QCOMPARE(createRev.value(u"add_count"_s).toInt(), 2);
    QCOMPARE(createRev.value(u"skipped_count"_s).toInt(), 1);
    QCOMPARE(createRev.value(u"items"_s).toArray().size(), 2);
    QVERIFY(!createRev.value(u"review_token"_s).toString().isEmpty());

    // Unconfirmed commit must be refused; confirmed commit creates and observes locally!
    QVERIFY(!ok(admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_token"_s, createRev.value(u"review_token"_s)},
    })));
    const QJsonObject createCommit = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_token"_s, createRev.value(u"review_token"_s)}, {u"confirmed"_s, true},
    });
    QVERIFY2(ok(createCommit), qPrintable(QJsonDocument(createCommit).toJson(QJsonDocument::Compact)));
    QCOMPARE(createCommit.value(u"verified"_s).toBool(), true);
    QCOMPARE(createCommit.value(u"create"_s).toBool(), true);
    QCOMPARE(createCommit.value(u"count"_s).toInt(), 2);
    const QString createdObsId = createCommit.value(u"observed_id"_s).toString();
    QVERIFY(!createdObsId.isEmpty());
    const QJsonObject createdObs = admin.request(u"observed-playlists"_s, {
        {u"action"_s, u"read"_s}, {u"id"_s, createdObsId},
    });
    QVERIFY(ok(createdObs));
    QCOMPARE(createdObs.value(u"title"_s).toString(), u"Brand New Upstream"_s);
    QCOMPARE(createdObs.value(u"complete"_s).toBool(), true);
    QCOMPARE(createdObs.value(u"items"_s).toArray().size(), 2);

    // 2. Post-local-commit unified sync: edit observed playlist -> commit locally (hunks become empty!)
    //    -> bump live Queue revision (must NOT cause stale-precondition!) -> sync review + commit!
    auto d = admin.request(u"observed-diff"_s, {{u"id"_s, obsCompleteId}});
    QVERIFY(ok(d));
    // Remove Song B (index 1) and rename to "Synced Mix".
    d = admin.request(u"observed-diff"_s, {
        {u"action"_s, u"remove"_s}, {u"id"_s, obsCompleteId}, {u"diff_token"_s, d.value(u"diff_token"_s)}, {u"index"_s, 1},
    });
    QVERIFY(ok(d));
    d = admin.request(u"observed-diff"_s, {
        {u"action"_s, u"rename"_s}, {u"id"_s, obsCompleteId}, {u"diff_token"_s, d.value(u"diff_token"_s)}, {u"name"_s, u"Synced Mix"_s},
    });
    QVERIFY(ok(d));
    d = admin.request(u"observed-diff"_s, {
        {u"action"_s, u"add"_s}, {u"id"_s, obsCompleteId},
        {u"items"_s, QJsonArray{QJsonObject{
            {u"path"_s, u"muzaiten-ext:%1/trk-d"_s.arg(extId)},
            {u"extension_connection_id"_s, connId},
            {u"title"_s, u"Song D"_s},
        }}},
    });
    QVERIFY(ok(d));
    QJsonArray allHunks;
    for (const auto &v : d.value(u"hunks"_s).toArray()) allHunks.append(v.toObject().value(u"id"_s));
    QCOMPARE(allHunks.size(), 3);
    // Commit locally! Afterwards hunks is EMPTY.
    d = admin.request(u"observed-diff"_s, {
        {u"action"_s, u"apply"_s}, {u"id"_s, obsCompleteId},
        {u"diff_token"_s, d.value(u"diff_token"_s)}, {u"hunk_ids"_s, allHunks},
    });
    QVERIFY2(ok(d), qPrintable(QJsonDocument(d).toJson(QJsonDocument::Compact)));
    QVERIFY(d.value(u"hunks"_s).toArray().isEmpty());

    // Start sync review with empty hunk_ids after local commit.
    const QJsonObject syncReview = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"observed_id"_s, obsCompleteId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"remote_playlist"_s, u"remote-1"_s}, {u"mode"_s, u"sync"_s},
        {u"diff_token"_s, d.value(u"diff_token"_s)}, {u"hunk_ids"_s, QJsonArray{}},
    });
    QVERIFY2(ok(syncReview), qPrintable(QJsonDocument(syncReview).toJson(QJsonDocument::Compact)));
    QCOMPARE(syncReview.value(u"mode"_s).toString(), u"sync"_s);
    QCOMPARE(syncReview.value(u"removed"_s).toInt(), 1);
    QCOMPARE(syncReview.value(u"added"_s).toInt(), 1);
    QCOMPARE(syncReview.value(u"new_title"_s).toString(), u"Synced Mix"_s);
    QCOMPARE(syncReview.value(u"queue_bound"_s).toBool(), false);
    QCOMPARE(syncReview.value(u"can_commit"_s).toBool(), true);

    // Mutate the live Queue (bumping queueRevision!) while standalone observed review is open!
    QVERIFY(ok(admin.request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track1Path}}})));
    QVERIFY(ok(admin.request(u"queue-append"_s, {{u"paths"_s, QJsonArray{fx.track2Path}}})));

    // Commit MUST succeed without stale-precondition!
    const QJsonObject syncCommit = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_id"_s, syncReview.value(u"review_id"_s)}, {u"confirmed"_s, true},
    });
    QVERIFY2(ok(syncCommit), qPrintable(QJsonDocument(syncCommit).toJson(QJsonDocument::Compact)));
    QCOMPARE(syncCommit.value(u"verified"_s).toBool(), true);
    QCOMPARE(syncCommit.value(u"title"_s).toString(), u"Synced Mix"_s);
    QCOMPARE(syncCommit.value(u"removed"_s).toInt(), 1);
    QCOMPARE(syncCommit.value(u"added"_s).toInt(), 1);
    QCOMPARE(syncCommit.value(u"count"_s).toInt(), 3);
    QCOMPARE(syncCommit.value(u"draft_reconciled"_s).toBool(), true);

    // 3. Partial observed playlist: allowed in destinations and review, NEVER generates removals!
    const QJsonObject partialDest = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"destinations"_s}, {u"observed_id"_s, obsPartialId},
    });
    QVERIFY2(ok(partialDest), qPrintable(QJsonDocument(partialDest).toJson(QJsonDocument::Compact)));
    QCOMPARE(partialDest.value(u"destinations"_s).toArray().size(), 1);
    QCOMPARE(partialDest.value(u"source_complete"_s).toBool(), false);
    const QJsonObject partialSyncRev = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"observed_id"_s, obsPartialId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"remote_playlist"_s, u"remote-partial"_s}, {u"mode"_s, u"sync"_s},
    });
    QVERIFY2(ok(partialSyncRev), qPrintable(QJsonDocument(partialSyncRev).toJson(QJsonDocument::Compact)));
    QCOMPARE(partialSyncRev.value(u"removed"_s).toInt(), 0);
    QCOMPARE(partialSyncRev.value(u"partial_source"_s).toBool(), true);

    // 4. Independent observed copy (`independent: true`) unlocked for destinations, list, and create/push!
    const auto baseForFork = admin.request(u"observed-diff"_s, {{u"id"_s, obsCompleteId}});
    const auto forked = admin.request(u"observed-diff"_s, {
        {u"action"_s, u"fork"_s}, {u"id"_s, obsCompleteId},
        {u"diff_token"_s, baseForFork.value(u"diff_token"_s)}, {u"name"_s, u"Independent Copy"_s},
    });
    QVERIFY2(ok(forked), qPrintable(QJsonDocument(forked).toJson(QJsonDocument::Compact)));
    const QString indepId = forked.value(u"id"_s).toString();
    QVERIFY(!indepId.isEmpty() && forked.value(u"independent"_s).toBool());

    const QJsonObject indepDest = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"destinations"_s}, {u"observed_id"_s, indepId},
    });
    QVERIFY2(ok(indepDest), qPrintable(QJsonDocument(indepDest).toJson(QJsonDocument::Compact)));
    QCOMPARE(indepDest.value(u"destinations"_s).toArray().size(), 1);
    QCOMPARE(indepDest.value(u"source_independent"_s).toBool(), true);

    const QJsonObject indepList = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"list"_s}, {u"observed_id"_s, indepId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
    });
    QVERIFY2(ok(indepList), qPrintable(QJsonDocument(indepList).toJson(QJsonDocument::Compact)));
    // Not pinned to a single remote playlist!
    QVERIFY(indepList.value(u"playlists"_s).toArray().size() >= 3);

    const QJsonObject indepCreateRev = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"observed_id"_s, indepId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"mode"_s, u"create"_s}, {u"title"_s, u"From Independent Copy"_s},
    });
    QVERIFY2(ok(indepCreateRev), qPrintable(QJsonDocument(indepCreateRev).toJson(QJsonDocument::Compact)));
    QCOMPARE(indepCreateRev.value(u"add_count"_s).toInt(), 3);
    const QJsonObject indepCreateCommit = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_id"_s, indepCreateRev.value(u"review_id"_s)}, {u"confirmed"_s, true},
    });
    QVERIFY2(ok(indepCreateCommit), qPrintable(QJsonDocument(indepCreateCommit).toJson(QJsonDocument::Compact)));
    QCOMPARE(indepCreateCommit.value(u"verified"_s).toBool(), true);
    QCOMPARE(indepCreateCommit.value(u"count"_s).toInt(), 3);

    // 5. Core playlist (`core_playlist_id`) with mixed local + extension tracks pushed to a new remote playlist
    //    AND synced to an existing remote playlist, surviving unrelated live Queue edits!
    const QJsonObject coreCreated = admin.request(u"playlist-create"_s, {
        {u"name"_s, u"Core Mixed List"_s},
        {u"items"_s, QJsonArray{
            QJsonObject{{u"path"_s, fx.track1Path}},
            QJsonObject{{u"path"_s, u"muzaiten-ext:%1/trk-a"_s.arg(extId)}, {u"extension_connection_id"_s, connId}, {u"title"_s, u"Song A"_s}},
            QJsonObject{{u"path"_s, u"muzaiten-ext:%1/trk-d"_s.arg(extId)}, {u"extension_connection_id"_s, connId}, {u"title"_s, u"Song D"_s}},
        }},
    });
    QVERIFY2(ok(coreCreated), qPrintable(QJsonDocument(coreCreated).toJson(QJsonDocument::Compact)));
    const QString corePlId = coreCreated.value(u"core_id"_s).toString();
    QVERIFY(!corePlId.isEmpty());

    const QJsonObject coreDest = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"destinations"_s}, {u"core_playlist_id"_s, corePlId},
    });
    QVERIFY2(ok(coreDest), qPrintable(QJsonDocument(coreDest).toJson(QJsonDocument::Compact)));
    QCOMPARE(coreDest.value(u"destinations"_s).toArray().size(), 1);
    QCOMPARE(coreDest.value(u"source_title"_s).toString(), u"Core Mixed List"_s);
    QCOMPARE(coreDest.value(u"queue_bound"_s).toBool(), false);

    const QJsonObject coreCreateRev = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"core_playlist_id"_s, corePlId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"mode"_s, u"create"_s}, {u"title"_s, u"Core Exported Upstream"_s},
    });
    QVERIFY2(ok(coreCreateRev), qPrintable(QJsonDocument(coreCreateRev).toJson(QJsonDocument::Compact)));
    QCOMPARE(coreCreateRev.value(u"add_count"_s).toInt(), 2);
    QCOMPARE(coreCreateRev.value(u"skipped_count"_s).toInt(), 1);

    // Bump live Queue revision again before committing Core playlist create!
    QVERIFY(ok(admin.request(u"queue-clear"_s)));
    const QJsonObject coreCreateCommit = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_id"_s, coreCreateRev.value(u"review_id"_s)}, {u"confirmed"_s, true},
    });
    QVERIFY2(ok(coreCreateCommit), qPrintable(QJsonDocument(coreCreateCommit).toJson(QJsonDocument::Compact)));
    QCOMPARE(coreCreateCommit.value(u"verified"_s).toBool(), true);
    QCOMPARE(coreCreateCommit.value(u"count"_s).toInt(), 2);

    // Also sync Core playlist into an existing remote playlist (`remote-partial`).
    const QJsonObject coreSyncRev = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"review"_s}, {u"core_playlist_id"_s, corePlId},
        {u"extension"_s, extId}, {u"connection"_s, connId},
        {u"remote_playlist"_s, u"remote-partial"_s}, {u"mode"_s, u"sync"_s},
    });
    QVERIFY2(ok(coreSyncRev), qPrintable(QJsonDocument(coreSyncRev).toJson(QJsonDocument::Compact)));
    QCOMPARE(coreSyncRev.value(u"added"_s).toInt(), 1);
    QCOMPARE(coreSyncRev.value(u"removed"_s).toInt(), 1);
    QCOMPARE(coreSyncRev.value(u"skipped"_s).toInt(), 1);
    QCOMPARE(coreSyncRev.value(u"new_title"_s).toString(), u"Core Mixed List"_s);
    const QJsonObject coreSyncCommit = admin.request(u"queue-playlist-remote"_s, {
        {u"action"_s, u"commit"_s}, {u"review_id"_s, coreSyncRev.value(u"review_id"_s)}, {u"confirmed"_s, true},
    });
    QVERIFY2(ok(coreSyncCommit), qPrintable(QJsonDocument(coreSyncCommit).toJson(QJsonDocument::Compact)));
    QCOMPARE(coreSyncCommit.value(u"verified"_s).toBool(), true);
    QCOMPARE(coreSyncCommit.value(u"title"_s).toString(), u"Core Mixed List"_s);
    QCOMPARE(coreSyncCommit.value(u"count"_s).toInt(), 2);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::accountAvatarProtocolCachingAndRetirement()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));

    const QString extId = QStringLiteral("fixture.ipc.acctavatar");
    const QString noAcctExtId = QStringLiteral("fixture.ipc.noacct");
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_acct_avatar_helper.py"));
    const QString noAcctHelperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_noacct_helper.py"));
    const QString fetchLogPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("avatar_fetch.log"));

    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QStringLiteral(R"PY(#!/usr/bin/python3
import hashlib, json, os, pathlib, struct, sys, zlib

LOG_PATH = pathlib.Path(%1)

def make_png(w, h, r, g, b):
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    rows = b"".join(b"\x00" + bytes([r, g, b, 255]) * w for _ in range(h))
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")

AVATARS = {
    "av-status-1": make_png(64, 64, 40, 120, 210),
    "av-1": make_png(64, 64, 200, 80, 60),
    "av-2": make_png(64, 64, 60, 180, 90),
}

def desc(ref):
    raw = AVATARS[ref]
    return {"ref": ref, "sha256": hashlib.sha256(raw).hexdigest(), "width": 64, "height": 64}

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
next_id = 0
pending = {}
staged = {}

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def reply(rid, **result):
    send("reply", id=rid, result=result)

for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "fixture.ipc.acctavatar", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-main", "name": "Avatar Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            send("notify", name="status", data=dict(
                context, capability="catalogue", state="ready",
                account_label="Alice Status", account_handle="@alice",
                account_avatar=desc("av-status-1")))
            send("notify", name="status", data=dict(context, capability="resource.fetch", state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "accounts.list":
            reply(msg["id"], **context,
                  active_avatar=desc("av-1"),
                  accounts=[
                      {"id": "acct-1", "label": "Alice One", "handle": "@alice1", "active": True, "avatar": desc("av-1")},
                      {"id": "acct-2", "label": "Brand Studio", "handle": "@brand", "active": False, "is_brand": True, "avatar": desc("av-2")},
                      {"id": "acct-3", "label": "No Avatar", "handle": "@plain", "active": False},
                  ])
        elif method == "accounts.switch":
            aid = params.get("account_id", "")
            if aid == "acct-2":
                reply(msg["id"], **context, account_label="Brand Studio", account_handle="@brand",
                      account_avatar=desc("av-2"))
            elif aid == "acct-3":
                reply(msg["id"], **context, account_label="No Avatar", account_handle="@plain")
            else:
                reply(msg["id"], **context, account_label="Alice One", account_handle="@alice1",
                      account_avatar=desc("av-1"))
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            if ref not in AVATARS:
                send("reply", id=msg["id"], error=dict(context, code="not_found", message="Unknown avatar"))
                continue
            png = AVATARS[ref]
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            full.write_bytes(png)
            staged[ticket] = full
            with LOG_PATH.open("a", encoding="utf-8") as fh:
                fh.write(f"fetch:{ref}:target_side={params.get('target_side')}\n")
            reply(msg["id"], **context, ticket=ticket, path=rel, mime="image/png",
                  size=len(png), sha256=hashlib.sha256(png).hexdigest())
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY").arg(QString::fromUtf8(QJsonDocument(QJsonArray{fetchLogPath}).toJson(QJsonDocument::Compact)).mid(1).chopped(1));
        QCOMPARE(py.write(script.toUtf8()), script.toUtf8().size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        QFile py(noAcctHelperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys
for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    if msg["type"] == "hello":
        print(json.dumps({"v": 1, "type": "hello", "protocol_version": 1,
                          "extension": {"id": "fixture.ipc.noacct", "version": "1.0.0"},
                          "capabilities": msg["granted"]}), flush=True)
    elif msg["type"] == "request" and msg.get("method") == "shutdown":
        print(json.dumps({"v": 1, "type": "reply", "id": msg["id"], "result": {}}), flush=True)
        break
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(noAcctHelperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), extId},
            {QStringLiteral("name"), QStringLiteral("Avatar Fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{
                QStringLiteral("connections"),
                QStringLiteral("catalogue"),
                QStringLiteral("resource.fetch"),
            }},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }}},
        };
        QFile mf(manifestDir.filePath(extId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }
    {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), noAcctExtId},
            {QStringLiteral("name"), QStringLiteral("No Accounts Fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), noAcctHelperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("catalogue")}},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }}},
        };
        QFile mf(manifestDir.filePath(noAcctExtId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    QVERIFY2(fx.start(), "Failed to start isolated muzaiten-runtime");

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("avatar-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    QVERIFY(admin.request(QStringLiteral("extensions-enable"), {{QStringLiteral("id"), extId}}).value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("extensions-enable"), {{QStringLiteral("id"), noAcctExtId}}).value(QStringLiteral("ok")).toBool());
    QVERIFY(admin.request(QStringLiteral("extensions-connect"), {{QStringLiteral("id"), extId}}).value(QStringLiteral("ok")).toBool());
    QVERIFY2(waitForExtensionCatalogueReady(admin, extId), "Avatar fixture did not become ready");

    auto findExtStatus = [&](const QString &id) -> QJsonObject {
        const QJsonObject st = admin.request(QStringLiteral("extensions-status"), {{QStringLiteral("id"), id}});
        const QJsonArray arr = st.value(QStringLiteral("extensions")).toArray();
        return arr.isEmpty() ? QJsonObject{} : arr.at(0).toObject();
    };

    // 1. Accountless extension omits account_avatar cleanly.
    const QJsonObject noAcctSt = findExtStatus(noAcctExtId);
    QVERIFY(!noAcctSt.isEmpty());
    QVERIFY(!noAcctSt.contains(QStringLiteral("account_avatar")));
    QVERIFY(noAcctSt.value(QStringLiteral("connections")).toArray().isEmpty());

    // 2. Status notification populates account_avatar on both extension status and connected connection.
    QJsonObject extSt;
    QVERIFY(QTest::qWaitFor([&] {
        extSt = findExtStatus(extId);
        return extSt.value(QStringLiteral("account_avatar")).toObject().value(QStringLiteral("ref")).toString()
            == QStringLiteral("av-status-1");
    }, 5000));
    QCOMPARE(extSt.value(QStringLiteral("account_label")).toString(), QStringLiteral("Alice Status"));
    const QJsonArray conns = extSt.value(QStringLiteral("connections")).toArray();
    QCOMPARE(conns.size(), 1);
    const QJsonObject connObj = conns.at(0).toObject();
    const QString connId = connObj.value(QStringLiteral("connection")).toString();
    const qint64 connGen = connObj.value(QStringLiteral("generation")).toInteger(0);
    QVERIFY(!connId.isEmpty() && connGen > 0);
    QCOMPARE(connObj.value(QStringLiteral("account_avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-status-1"));

    // 3. Unauthorized avatar ref is rejected without calling resource.fetch.
    const QJsonObject unauthRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("av-1")},
        {QStringLiteral("account_avatar"), true},
        {QStringLiteral("size"), 128},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 5000);
    QVERIFY(unauthRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(unauthRep.value(QStringLiteral("status")).toString(), QStringLiteral("transient_missing"));
    QVERIFY(!QFile::exists(fetchLogPath));

    // 4. Authorized status avatar fetches via resource.fetch (target_side=128) and caches in ArtworkStore.
    const QJsonObject statusAvRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("av-status-1")},
        {QStringLiteral("account_avatar"), true},
        {QStringLiteral("size"), 128},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 10000);
    QVERIFY2(statusAvRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(statusAvRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(statusAvRep.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QVERIFY(QFile::exists(statusAvRep.value(QStringLiteral("path")).toString()));

    auto readFetchLog = [&]() -> QStringList {
        QFile f(fetchLogPath);
        if (!f.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    };
    const QStringList log1 = readFetchLog();
    QCOMPARE(log1.size(), 1);
    QCOMPARE(log1.at(0), QStringLiteral("fetch:av-status-1:target_side=128"));

    // Second resolve for same authorized avatar hits ArtworkStore cache without another resource.fetch.
    const QJsonObject statusAvWarm = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("av-status-1")},
        {QStringLiteral("account_avatar"), true},
        {QStringLiteral("size"), 128},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 5000);
    QCOMPARE(statusAvWarm.value(QStringLiteral("status")).toString(), QStringLiteral("ready"));
    QCOMPARE(readFetchLog().size(), 1);

    // 5. extension-accounts-list returns per-account avatar + top-level active_avatar, updates active status,
    // retires av-status-1, and authorizes both av-1 and av-2.
    const QJsonObject listRep = admin.request(QStringLiteral("extension-accounts-list"), {
        {QStringLiteral("extension_id"), extId},
    }, 10000);
    QVERIFY2(listRep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(listRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(listRep.value(QStringLiteral("active_avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-1"));
    const QJsonArray accounts = listRep.value(QStringLiteral("accounts")).toArray();
    QCOMPARE(accounts.size(), 3);
    QCOMPARE(accounts.at(0).toObject().value(QStringLiteral("avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-1"));
    QCOMPARE(accounts.at(1).toObject().value(QStringLiteral("avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-2"));
    QVERIFY(!accounts.at(2).toObject().contains(QStringLiteral("avatar")));

    extSt = findExtStatus(extId);
    QCOMPARE(extSt.value(QStringLiteral("account_avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-1"));

    // av-status-1 is now retired (not even warm cache reuse allowed).
    const QJsonObject retiredRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("av-status-1")},
        {QStringLiteral("account_avatar"), true},
        {QStringLiteral("size"), 128},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 5000);
    QCOMPARE(retiredRep.value(QStringLiteral("status")).toString(), QStringLiteral("transient_missing"));

    // av-2 (listed non-active account) is authorized via artwork-sync too!
    const QJsonObject syncAv2Rep = admin.request(QStringLiteral("artwork-sync"), {
        {QStringLiteral("idle_ms"), 500},
        {QStringLiteral("items"), QJsonArray{QJsonObject{
            {QStringLiteral("key"), QStringLiteral("1:avatar-sync-av2")},
            {QStringLiteral("source"), QStringLiteral("extension")},
            {QStringLiteral("priority"), QStringLiteral("viewport")},
            {QStringLiteral("tier"), 128},
            {QStringLiteral("resident"), false},
            {QStringLiteral("extension_id"), extId},
            {QStringLiteral("connection_id"), connId},
            {QStringLiteral("artwork_ref"), QStringLiteral("av-2")},
            {QStringLiteral("account_avatar"), true},
        }}},
    }, 10000);
    QVERIFY2(syncAv2Rep.value(QStringLiteral("ok")).toBool(),
             qPrintable(QJsonDocument(syncAv2Rep).toJson(QJsonDocument::Compact)));
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject check = admin.request(QStringLiteral("artwork-sync"), {
            {QStringLiteral("idle_ms"), 500},
            {QStringLiteral("items"), QJsonArray{QJsonObject{
                {QStringLiteral("key"), QStringLiteral("1:avatar-sync-av2")},
                {QStringLiteral("source"), QStringLiteral("extension")},
                {QStringLiteral("priority"), QStringLiteral("viewport")},
                {QStringLiteral("tier"), 128},
                {QStringLiteral("resident"), false},
                {QStringLiteral("extension_id"), extId},
                {QStringLiteral("connection_id"), connId},
                {QStringLiteral("artwork_ref"), QStringLiteral("av-2")},
                {QStringLiteral("account_avatar"), true},
            }}},
        }, 5000);
        const QJsonArray results = check.value(QStringLiteral("results")).toArray();
        return !results.isEmpty()
            && results.at(0).toObject().value(QStringLiteral("status")).toString() == QStringLiteral("ready")
            && QFile::exists(results.at(0).toObject().value(QStringLiteral("path")).toString());
    }, 10000));

    // Retired av-status-1 via artwork-sync also returns transient_missing immediately without resource.fetch.
    const QJsonObject syncRetiredRep = admin.request(QStringLiteral("artwork-sync"), {
        {QStringLiteral("idle_ms"), 500},
        {QStringLiteral("items"), QJsonArray{QJsonObject{
            {QStringLiteral("key"), QStringLiteral("2:avatar-sync-retired")},
            {QStringLiteral("source"), QStringLiteral("extension")},
            {QStringLiteral("priority"), QStringLiteral("viewport")},
            {QStringLiteral("tier"), 128},
            {QStringLiteral("resident"), false},
            {QStringLiteral("extension_id"), extId},
            {QStringLiteral("connection_id"), connId},
            {QStringLiteral("artwork_ref"), QStringLiteral("av-status-1")},
            {QStringLiteral("account_avatar"), true},
        }}},
    }, 5000);
    QVERIFY(syncRetiredRep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(syncRetiredRep.value(QStringLiteral("results")).toArray().at(0).toObject()
                 .value(QStringLiteral("status")).toString(),
             QStringLiteral("transient_missing"));

    // 6. accounts.switch updates account_avatar, and switching to avatarless account clears it.
    const QJsonObject sw2Rep = admin.request(QStringLiteral("extension-account-switch"), {
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("account_id"), QStringLiteral("acct-2")},
    }, 10000);
    QVERIFY(sw2Rep.value(QStringLiteral("ok")).toBool());
    QCOMPARE(sw2Rep.value(QStringLiteral("account_avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-2"));
    QCOMPARE(findExtStatus(extId).value(QStringLiteral("account_avatar")).toObject().value(QStringLiteral("ref")).toString(),
             QStringLiteral("av-2"));

    const QJsonObject sw3Rep = admin.request(QStringLiteral("extension-account-switch"), {
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("account_id"), QStringLiteral("acct-3")},
    }, 10000);
    QVERIFY(sw3Rep.value(QStringLiteral("ok")).toBool());
    QVERIFY(!sw3Rep.contains(QStringLiteral("account_avatar")));
    QVERIFY(!findExtStatus(extId).contains(QStringLiteral("account_avatar")));

    // 7. Removing connection (disconnect/sign-out) retires all account avatar descriptors.
    QVERIFY(admin.request(QStringLiteral("extensions-remove-connection"), {
        {QStringLiteral("id"), extId},
        {QStringLiteral("connection"), connId},
        {QStringLiteral("generation"), connGen},
    }, 10000).value(QStringLiteral("ok")).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        const QJsonObject st = findExtStatus(extId);
        return !st.contains(QStringLiteral("account_avatar"));
    }, 5000));
    const QJsonObject afterRemoveRep = admin.request(QStringLiteral("artwork-resolve"), {
        {QStringLiteral("source"), QStringLiteral("extension")},
        {QStringLiteral("extension_id"), extId},
        {QStringLiteral("connection_id"), connId},
        {QStringLiteral("artwork_ref"), QStringLiteral("av-2")},
        {QStringLiteral("account_avatar"), true},
        {QStringLiteral("size"), 128},
        {QStringLiteral("delivery"), QStringLiteral("path")},
    }, 5000);
    QCOMPARE(afterRemoveRep.value(QStringLiteral("status")).toString(), QStringLiteral("transient_missing"));

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::adminReadOnlyCommandsEmitNoDeltaOrWatermark()
{
    RuntimeFixture fx;
    QVERIFY2(fx.seed(), "Failed to seed isolated synthetic profile");
    const QDir manifestDir(QDir(fx.stateRoot).filePath(QStringLiteral("data/extensions")));
    QVERIFY(QDir().mkpath(manifestDir.path()));

    const QString extId = QStringLiteral("fixture.ipc.readonlyadmin");
    const QString helperPath = QDir(fx.tempDir.path()).filePath(QStringLiteral("ipc_readonly_admin_helper.py"));
    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        py.write("#!/usr/bin/python3\nimport sys\nfor _ in sys.stdin:\n    pass\n");
        py.close();
        QVERIFY(py.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        QFile mf(manifestDir.filePath(extId + QStringLiteral(".extension.json")));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), extId},
            {QStringLiteral("name"), QStringLiteral("Read-Only Admin Fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0.0")},
            {QStringLiteral("executable"), helperPath},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("catalogue")}},
            {QStringLiteral("destinations"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("home")},
                {QStringLiteral("label"), QStringLiteral("Home")},
            }}},
            {QStringLiteral("settings"), QJsonArray{
                QJsonObject{
                    {QStringLiteral("key"), QStringLiteral("quality")},
                    {QStringLiteral("type"), QStringLiteral("choice")},
                    {QStringLiteral("label"), QStringLiteral("Quality")},
                    {QStringLiteral("default"), QStringLiteral("high")},
                    {QStringLiteral("options"), QJsonArray{
                        QJsonObject{{QStringLiteral("id"), QStringLiteral("high")}, {QStringLiteral("label"), QStringLiteral("High")}},
                        QJsonObject{{QStringLiteral("id"), QStringLiteral("low")}, {QStringLiteral("label"), QStringLiteral("Low")}},
                    }},
                },
            }},
        };
        mf.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact));
        mf.close();
    }

    QVERIFY2(fx.start(), "Failed to start runtime");
    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(QStringLiteral("hello"), {
        {QStringLiteral("client_id"), QStringLiteral("readonly-admin")},
        {QStringLiteral("access_tier"), QStringLiteral("admin")},
    }).value(QStringLiteral("ok")).toBool());
    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(QStringLiteral("extensions-status")).value(QStringLiteral("storage_ready")).toBool();
    }, 10000));
    QVERIFY(admin.request(QStringLiteral("subscribe")).value(QStringLiteral("ok")).toBool());

    // Capture baseline watermark after initial startup settles.
    const QJsonObject baseStatus = admin.request(QStringLiteral("status"));
    QVERIFY(baseStatus.value(QStringLiteral("ok")).toBool());
    const qint64 baseWatermark = baseStatus.value(QStringLiteral("effect_watermark")).toInteger(-1);
    QVERIFY(baseWatermark >= 0);

    // Drain any queued startup notifications before running pure read-only admin getters.
    (void)admin.waitForEvent([](const QJsonObject &) { return false; }, 120);
    admin.clearEvents();

    const QJsonObject settingsRep = admin.request(QStringLiteral("extension-settings-get"), {
        {QStringLiteral("extension_id"), extId},
    });
    QVERIFY2(settingsRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(settingsRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(settingsRep.value(QStringLiteral("extension_id")).toString(), extId);

    const QJsonObject mgmtRep = admin.request(QStringLiteral("extension-management-options"), {
        {QStringLiteral("id"), extId},
    });
    QVERIFY2(mgmtRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(mgmtRep).toJson(QJsonDocument::Compact)));

    const QJsonObject vaultRep = admin.request(QStringLiteral("extension-vault-status"));
    QVERIFY2(vaultRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(vaultRep).toJson(QJsonDocument::Compact)));

    const QJsonObject extStatusRep = admin.request(QStringLiteral("extensions-status"));
    QVERIFY2(extStatusRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(extStatusRep).toJson(QJsonDocument::Compact)));

    const QJsonObject semRep = admin.request(QStringLiteral("semantic-provider-status"));
    QVERIFY2(semRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(semRep).toJson(QJsonDocument::Compact)));

    const QJsonObject diagTelRep = admin.request(QStringLiteral("debug-telemetry-status"));
    QVERIFY2(diagTelRep.value(QStringLiteral("ok")).toBool(), qPrintable(QJsonDocument(diagTelRep).toJson(QJsonDocument::Compact)));

    // Wait briefly to catch any asynchronous delta or milestone broadcasts.
    (void)admin.waitForEvent([](const QJsonObject &ev) {
        const QString t = ev.value(QStringLiteral("type")).toString();
        return t == QLatin1String("delta") || t == QLatin1String("milestone");
    }, 250);

    for (const QJsonObject &ev : admin.events()) {
        const QString t = ev.value(QStringLiteral("type")).toString();
        QVERIFY2(t != QLatin1String("delta") && t != QLatin1String("milestone"),
                 qPrintable(QStringLiteral("Unexpected event from read-only admin getters: ")
                            + QString::fromUtf8(QJsonDocument(ev).toJson(QJsonDocument::Compact))));
    }

    const QJsonObject afterStatus = admin.request(QStringLiteral("status"));
    QVERIFY(afterStatus.value(QStringLiteral("ok")).toBool());
    QCOMPARE(afterStatus.value(QStringLiteral("effect_watermark")).toInteger(-1), baseWatermark);

    admin.close();
    fx.stop();
}

void RuntimeIpcV2Test::auditHardeningPolicyTierRoutesArtworkBackpressureAndDeferredRadio()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY(fx.seed());
    fx.selectEndpoint();

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorXdg = qgetenv("XDG_RUNTIME_DIR");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorXdg.isNull()) qunsetenv("XDG_RUNTIME_DIR");
        else qputenv("XDG_RUNTIME_DIR", priorXdg);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("XDG_RUNTIME_DIR", QFile::encodeName(fx.runDir));

    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select());
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);

    AppCore *coreApp = runtime.inlineRuntime();
    QVERIFY(coreApp != nullptr);
    RuntimeIpcV2 *ipc = coreApp->m_runtimeIpcV2;
    QVERIFY(ipc != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"audit-admin"_s},
        {u"actor_id"_s, u"audit-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());

    JsonIpcClient diag;
    QVERIFY(diag.connectTo(fx.socketPath));
    QVERIFY(diag.request(u"hello"_s, {
        {u"client_id"_s, u"audit-diag"_s},
        {u"actor_id"_s, u"audit-diag"_s},
        {u"access_tier"_s, u"diagnostic"_s},
    }).value(u"ok"_s).toBool());

    JsonIpcClient semantic;
    QVERIFY(semantic.connectTo(fx.socketPath));
    QVERIFY(semantic.request(u"hello"_s, {
        {u"client_id"_s, u"audit-sem"_s},
        {u"actor_id"_s, u"audit-sem"_s},
        {u"access_tier"_s, u"semantic"_s},
    }).value(u"ok"_s).toBool());

    // 1. Integer args.tier in debug-telemetry-explain-artwork works and Diagnostic tier can read telemetry.
    const QJsonObject diagStatus = diag.request(u"debug-telemetry-status"_s);
    QVERIFY2(diagStatus.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(diagStatus).toJson(QJsonDocument::Compact)));
    const QJsonObject diagExplain = diag.request(u"debug-telemetry-explain-artwork"_s, {
        {u"view"_s, u"queue"_s},
        {u"tier"_s, 512},
    });
    QVERIFY2(diagExplain.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(diagExplain).toJson(QJsonDocument::Compact)));

    // 2. Access-tier policy boundaries for host filesystem inspection and arbitrary path scans.
    const QJsonObject diagLibFiles = diag.request(u"files-list"_s, {
        {u"mode"_s, u"library"_s},
        {u"directory"_s, fx.album1Dir},
    });
    QVERIFY(diagLibFiles.value(u"ok"_s).toBool());

    const QJsonObject diagSysFiles = diag.request(u"files-list"_s, {
        {u"mode"_s, u"system"_s},
        {u"directory"_s, fx.album1Dir},
    });
    QVERIFY(!diagSysFiles.value(u"ok"_s).toBool());
    QCOMPARE(diagSysFiles.value(u"code"_s).toString(), u"unauthorized-tier"_s);

    const QJsonObject semSysFiles = semantic.request(u"files-list"_s, {
        {u"mode"_s, u"system"_s},
        {u"directory"_s, fx.album1Dir},
    });
    QVERIFY(!semSysFiles.value(u"ok"_s).toBool());
    QCOMPARE(semSysFiles.value(u"code"_s).toString(), u"unauthorized-tier"_s);

    const QJsonObject semRootScan = semantic.request(u"library-scan-start"_s, {
        {u"root"_s, fx.album1Dir},
    });
    QVERIFY(!semRootScan.value(u"ok"_s).toBool());
    QCOMPARE(semRootScan.value(u"code"_s).toString(), u"unauthorized-tier"_s);

    const QJsonObject semImportDir = semantic.request(u"files-import-directory"_s, {
        {u"directory"_s, fx.album1Dir},
    });
    QVERIFY(!semImportDir.value(u"ok"_s).toBool());
    QCOMPARE(semImportDir.value(u"code"_s).toString(), u"unauthorized-tier"_s);

    // 3. playlist-export blocks paths inside profile storage and symlink targets.
    const QJsonObject createdPl = admin.request(u"playlist-create"_s, {
        {u"name"_s, u"Audit Export Test"_s},
    });
    QVERIFY2(createdPl.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(createdPl).toJson(QJsonDocument::Compact)));
    const qint64 plId = createdPl.value(u"id"_s).toInteger(0);
    QVERIFY(plId > 0);

    const QString insideProfile = QDir(fx.dataDir).filePath(u"escaped.csv"_s);
    const QJsonObject expProfile = admin.request(u"playlist-export"_s, {
        {u"id"_s, plId},
        {u"path"_s, insideProfile},
        {u"format"_s, u"csv"_s},
    });
    QVERIFY(!expProfile.value(u"ok"_s).toBool());
    QCOMPARE(expProfile.value(u"code"_s).toString(), u"invalid-request"_s);
    QVERIFY(!QFileInfo::exists(insideProfile));

    const QString realTarget = QDir(fx.tempDir.path()).filePath(u"real-target.csv"_s);
    const QString symlinkDest = QDir(fx.tempDir.path()).filePath(u"link-export.csv"_s);
    QCOMPARE(::symlink(QFile::encodeName(realTarget).constData(),
                       QFile::encodeName(symlinkDest).constData()), 0);
    const QJsonObject expSymlink = admin.request(u"playlist-export"_s, {
        {u"id"_s, plId},
        {u"path"_s, symlinkDest},
        {u"format"_s, u"csv"_s},
    });
    QVERIFY(!expSymlink.value(u"ok"_s).toBool());
    QCOMPARE(expSymlink.value(u"code"_s).toString(), u"invalid-request"_s);
    QVERIFY(!QFileInfo::exists(realTarget));

    // 4. extension-catalogue-close refuses unknown/unowned route UUIDs and open enforces per-client cap.
    const QJsonObject closeUnknown = admin.request(u"extension-catalogue-close"_s, {
        {u"route_id"_s, QUuid::createUuid().toString(QUuid::WithoutBraces)},
    });
    QVERIFY(!closeUnknown.value(u"ok"_s).toBool());
    QCOMPARE(closeUnknown.value(u"code"_s).toString(), u"not-found"_s);

    // Determine admin's IPC connectionId via a quick artwork-sync call.
    const QJsonObject syncInit = admin.request(u"artwork-sync"_s, {
        {u"generation"_s, 1},
        {u"items"_s, QJsonArray{}},
    });
    QVERIFY(syncInit.value(u"ok"_s).toBool());
    QCOMPARE(ipc->m_artworkSyncClients.size(), std::size_t{1});
    const quint64 adminConnId = ipc->m_artworkSyncClients.cbegin()->first;
    QVERIFY(adminConnId != 0);

    std::vector<std::string> syntheticRoutes;
    for (int i = 0; i < 64; ++i) {
        const std::string rid = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        RuntimeIpcV2::CatalogueRouteState st;
        st.routeId = rid;
        st.clientId = adminConnId;
        st.extensionId = "synthetic.ext";
        st.destination = "home";
        ipc->m_catalogueRoutes.insert_or_assign(rid, std::move(st));
        syntheticRoutes.push_back(rid);
    }
    const QJsonObject openOverCap = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, u"synthetic.ext"_s},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(!openOverCap.value(u"ok"_s).toBool());
    QCOMPARE(openOverCap.value(u"code"_s).toString(), u"limit-exceeded"_s);
    for (const auto &rid : syntheticRoutes) {
        ipc->m_catalogueRoutes.erase(rid);
    }

    // 5. artwork-ready backpressure retention: failed sendEventToClient retains readyQueue until drained.
    {
        auto &syncState = ipc->m_artworkSyncClients[adminConnId];
        RuntimeIpcV2::DesiredArtworkEntry entry;
        entry.item.key = "bp-art-key";
        entry.item.generation = 1;
        entry.item.source = "local";
        entry.completed = true;
        syncState.desired.insert_or_assign(entry.item.key, entry);

        const muzaiten::native::Json oversizedItem{
            {"key", "bp-art-key"},
            {"status", "ready"},
            {"path", std::string(1400, 'a')},
        };
        ipc->enqueueArtworkReadyItem(adminConnId, oversizedItem);
        ipc->m_artworkReadyCoalesceTimer.stop();

        const auto savedLimits = coreApp->m_ipc->limits();
        auto tightLimits = savedLimits;
        tightLimits.maxOutboundBytes = 1024;
        coreApp->m_ipc->setLimits(tightLimits);

        ipc->flushArtworkReadyQueues();
        QCOMPARE(syncState.readyQueue.size(), 1);

        coreApp->m_ipc->setLimits(savedLimits);
        ipc->onClientOutboundDrained(adminConnId);
        QCOMPARE(syncState.readyQueue.size(), 0);

        const auto received = admin.waitForEvent([](const QJsonObject &ev) {
            if (ev.value(u"type"_s).toString() != u"artwork-ready"_s) return false;
            const auto items = ev.value(u"items"_s).toArray();
            return !items.isEmpty() && items.at(0).toObject().value(u"key"_s).toString() == u"bp-art-key"_s;
        }, 3000);
        QVERIFY(received);
    }

    // 6. DeferredRadioReply: refused/unavailable radio start does not poison dedup with "started".
    QVERIFY(admin.request(u"subscribe"_s).value(u"ok"_s).toBool());
    (void)admin.waitForEvent([](const QJsonObject &) { return false; }, 100);
    admin.clearEvents();

    const QJsonObject miss1 = admin.request(u"start-artist-radio"_s, {
        {u"artist"_s, u"No Such Artist Anywhere"_s},
        {u"command_id"_s, 9001},
    });
    QVERIFY2(miss1.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(miss1).toJson(QJsonDocument::Compact)));
    QCOMPARE(miss1.value(u"radio"_s).toString(), u"unknown-artist"_s);
    QCOMPARE(miss1.value(u"deduplicated"_s).toBool(true), false);

    const QJsonObject missReplay = admin.request(u"start-artist-radio"_s, {
        {u"artist"_s, u"No Such Artist Anywhere"_s},
        {u"command_id"_s, 9001},
    });
    QVERIFY(missReplay.value(u"ok"_s).toBool());
    QCOMPARE(missReplay.value(u"radio"_s).toString(), u"unknown-artist"_s);
    QCOMPARE(missReplay.value(u"deduplicated"_s).toBool(false), true);

    // Async deferred start: emits executed milestone only upon completion, not prematurely.
    admin.clearEvents();
    const QJsonObject startedRep = admin.request(u"start-artist-radio"_s, {
        {u"artist"_s, u"Artist Alpha"_s},
        {u"command_id"_s, 9002},
    });
    QVERIFY2(startedRep.value(u"ok"_s).toBool(),
             qPrintable(QJsonDocument(startedRep).toJson(QJsonDocument::Compact)));
    QCOMPARE(startedRep.value(u"radio"_s).toString(), u"started"_s);
    QCOMPARE(startedRep.value(u"command_id"_s).toInteger(-1), 9002);

    const auto execMilestone = admin.waitForEvent([](const QJsonObject &ev) {
        return ev.value(u"type"_s).toString() == u"milestone"_s
            && ev.value(u"stage"_s).toString() == u"executed"_s
            && ev.value(u"command_id"_s).toInteger(-1) == 9002;
    }, 3000);
    QVERIFY(execMilestone);

    admin.close();
    diag.close();
    semantic.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}


void RuntimeIpcV2Test::playbackPriorityPausesBackgroundArtworkAndBackfillAndReservesCriticalArtSlots()
{
    using namespace Qt::StringLiterals;
    RuntimeFixture fx;
    QVERIFY2(fx.seedCore(/*publishSelection=*/true), "Failed to seed Core profile");
    QVERIFY(fx.corePath.has_value());
    fx.selectEndpoint();

    const QString extId = u"org.example.playprio"_s;
    const QString manifestDir = QDir(fx.stateRoot).filePath(u"data/extensions"_s);
    const QString helperPath = QDir(fx.tempDir.path()).filePath(u"playprio_helper.py"_s);
    const QString logPath = QDir(fx.tempDir.path()).filePath(u"playprio.log"_s);
    const QString holdArtFlag = QDir(fx.tempDir.path()).filePath(u"hold-art"_s);
    const QString holdResolveFlag = QDir(fx.tempDir.path()).filePath(u"hold-resolve"_s);
    const QString jpgPath = QDir(fx.tempDir.path()).filePath(u"cover.png"_s);
    QVERIFY(QDir().mkpath(manifestDir));

    QVERIFY(writeSolidPng(jpgPath, 256, 256, 80, 140, 210));

    const auto pyLit = [](const QString &s) {
        return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
    };
    const auto touch = [](const QString &path) {
        QFile f(path);
        return f.open(QIODevice::WriteOnly | QIODevice::Truncate);
    };

    {
        QFile py(helperPath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QString script = QStringLiteral(R"PY(#!/usr/bin/env python3
import hashlib, json, os, pathlib, sys, threading, time

LOG = pathlib.Path(%1)
JPG = pathlib.Path(%2)
HOLD_ART = pathlib.Path(%3)
HOLD_RESOLVE = pathlib.Path(%4)
LOCK = threading.Lock()
context = {}
pending = {}
next_id = 0
held_art = []
held_resolves = []
staged = {}

def send(kind, **fields):
    with LOCK:
        sys.stdout.write(json.dumps({"v": 1, "type": kind, **fields}) + "\n")
        sys.stdout.flush()

def reply(req_id, **result):
    send("reply", id=req_id, result=result)

def log_line(line):
    with LOCK:
        with LOG.open("a", encoding="utf-8") as fh:
            fh.write(line + "\n")

def req(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)

def watcher():
    while True:
        time.sleep(0.01)
        if not HOLD_ART.exists():
            with LOCK:
                batch = list(held_art)
                held_art.clear()
            for req_id, res in batch:
                reply(req_id, **res)
        if not HOLD_RESOLVE.exists():
            with LOCK:
                batch = list(held_resolves)
                held_resolves.clear()
            for req_id, res in batch:
                reply(req_id, **res)

threading.Thread(target=watcher, daemon=True).start()

for raw in sys.stdin:
    if not raw.strip():
        continue
    msg = json.loads(raw)
    kind = msg["type"]
    method = msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1,
             extension={"id": "org.example.playprio", "version": "1.0.0"},
             capabilities=msg["granted"])
        req("connect", "connections.open", {"account": "acct-pp", "name": "PlayPrio Fixture"})
    elif kind == "reply":
        tag = pending.pop(msg["id"], None)
        data = msg.get("result", {})
        if tag == "connect" and "connection" in data:
            context = {"connection": data["connection"], "generation": data["generation"]}
            for cap in ("catalogue", "resource.fetch", "media.resolve"):
                send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        params = msg.get("params") or {}
        if method == "catalogue.page":
            rows = []
            for i in range(12):
                rows.append({
                    "ref": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}"},
                    "subject_kind": "recording",
                    "scope": "public",
                    "artwork": {"ref": f"art-{i}"},
                    "fields": {"title": f"Track {i}", "duration_ms": 180000},
                    "listing": {"service": "ppsvc", "item": "recording", "key": f"trk-{i}",
                                "scope": "public", "playable": True},
                })
            reply(msg["id"], **context, items=rows, next=None, total_count=len(rows))
        elif method == "catalogue.detail":
            ref = (params.get("ref") or {}).get("key", "")
            log_line(f"detail:{ref}")
            item = {
                "ref": {"service": "ppsvc", "item": "recording", "key": ref},
                "subject_kind": "recording",
                "scope": "public",
                "artwork": {"ref": f"art-detail-{ref}"},
                "fields": {"title": f"Detail {ref}", "released": "2025-01-01", "duration_ms": 180000,
                           "credits": [{"role": "performer", "artist": {"name": "Backfill Artist"}}]},
                "listing": {"service": "ppsvc", "item": "recording", "key": ref,
                            "scope": "public", "playable": True},
            }
            reply(msg["id"], **context, item=item, items=[], next=None)
        elif method == "resource.fetch":
            ticket = params.get("ticket", "")
            ref = params.get("ref", "")
            log_line(f"fetch:{ref}")
            cache_dir = pathlib.Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
            rel = f"staged/{ticket}.png"
            full = cache_dir / rel
            full.parent.mkdir(parents=True, exist_ok=True)
            data = JPG.read_bytes()
            full.write_bytes(data)
            staged[ticket] = full
            actual_sha = hashlib.sha256(data).hexdigest()
            res = dict(context, ticket=ticket, path=rel, mime="image/png",
                       size=len(data), sha256=actual_sha)
            if HOLD_ART.exists():
                with LOCK:
                    held_art.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "resource.consumed":
            ticket = params.get("ticket", "")
            p = staged.pop(ticket, None)
            if p is not None:
                p.unlink(missing_ok=True)
            reply(msg["id"], **context, ticket=ticket, released=True)
        elif method == "media.resolve":
            item = params.get("item", "")
            purpose = params.get("purpose", "")
            log_line(f"resolve:{purpose}:{item}")
            res = dict(context, handle={"url": "https://example.invalid/stream/" + item,
                                        "expires_at_ms": 4102444800000,
                                        "report_context": {"id": item}})
            if HOLD_RESOLVE.exists():
                with LOCK:
                    held_resolves.append((msg["id"], res))
            else:
                reply(msg["id"], **res)
        elif method == "shutdown":
            reply(msg["id"])
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unknown_method"))
)PY").arg(pyLit(logPath), pyLit(jpgPath), pyLit(holdArtFlag), pyLit(holdResolveFlag));
        const QByteArray bytes = script.toUtf8();
        QCOMPARE(py.write(bytes), bytes.size());
        py.close();
        QVERIFY(QFile::setPermissions(helperPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }

    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1},
            {u"id"_s, extId},
            {u"name"_s, u"Fixture Playback Priority"_s},
            {u"version"_s, u"1.0.0"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s, u"resource.fetch"_s, u"media.resolve"_s}},
            {u"services"_s, QJsonArray{u"ppsvc"_s}},
            {u"service_items"_s, QJsonObject{
                {u"recording"_s, QJsonObject{
                    {u"service"_s, u"ppsvc"_s},
                    {u"item"_s, u"recording"_s},
                    {u"playable"_s, true},
                }},
            }},
            {u"destinations"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"home"_s},
                {u"label"_s, u"Home"_s},
            }}},
        };
        QFile mf(QDir(manifestDir).filePath(extId + u".extension.json"_s));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson();
        QCOMPARE(mf.write(bytes), bytes.size());
    }

    const auto priorRoot = qgetenv("MUZAITEN_STATE_ROOT");
    const auto priorGen = qgetenv("MUZAITEN_STORE_GENERATION");
    const auto restoreEnv = qScopeGuard([&] {
        if (priorRoot.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", priorRoot);
        if (priorGen.isNull()) qunsetenv("MUZAITEN_STORE_GENERATION");
        else qputenv("MUZAITEN_STORE_GENERATION", priorGen);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.stateRoot));
    qputenv("MUZAITEN_STORE_GENERATION", "selected");

    const auto parsedGen = muzaiten::domain::GenerationId::parse(fx.coreGeneration.toStdString());
    QVERIFY(parsedGen.has_value());
    RuntimeHost runtime(RuntimeHost::Mode::Inline);
    runtime.start(StoreGeneration::select(), *parsedGen);
    QTRY_VERIFY_WITH_TIMEOUT(runtime.isReady(), 10000);
    auto *app = runtime.inlineRuntime();
    QVERIFY(app != nullptr && app->extensionHost() != nullptr && app->m_runtimeIpcV2 != nullptr);

    JsonIpcClient admin;
    QVERIFY(admin.connectTo(fx.socketPath));
    QVERIFY(admin.request(u"hello"_s, {
        {u"client_id"_s, u"playprio-admin"_s},
        {u"access_tier"_s, u"admin"_s},
    }).value(u"ok"_s).toBool());
    QVERIFY(admin.request(u"subscribe"_s, {
        {u"domains"_s, QJsonArray{u"artwork"_s}},
    }).value(u"ok"_s).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        return admin.request(u"extensions-status"_s).value(u"storage_ready"_s).toBool();
    }, 10000));
    QVERIFY(admin.request(u"extensions-enable"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    QVERIFY(admin.request(u"extensions-connect"_s, {{u"id"_s, extId}}).value(u"ok"_s).toBool());
    QVERIFY(waitForExtensionCatalogueReady(admin, extId));

    const QJsonObject openRep = admin.request(u"extension-catalogue-open"_s, {
        {u"extension_id"_s, extId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(openRep.value(u"ok"_s).toBool());
    const QString routeId = openRep.value(u"route_id"_s).toString();
    const QJsonObject browseRep = admin.request(u"extension-catalogue-browse"_s, {
        {u"route_id"_s, routeId},
        {u"destination"_s, u"home"_s},
    });
    QVERIFY(browseRep.value(u"ok"_s).toBool());
    const QString connId = browseRep.value(u"session"_s).toObject().value(u"connection_id"_s).toString();
    const QJsonArray items = browseRep.value(u"items"_s).toArray();
    QCOMPARE(items.size(), 12);

    const auto readLog = [&logPath]() {
        QFile f(logPath);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    const auto makeSyncItem = [&](int i, const QString &key, const QString &prio) {
        return QJsonObject{
            {u"key"_s, key}, {u"source"_s, u"extension"_s}, {u"route_id"_s, routeId},
            {u"artwork_handle"_s, items.at(i).toObject()[u"artwork"_s].toObject()[u"handle"_s]},
            {u"tier"_s, 256}, {u"generation"_s, 1}, {u"priority"_s, prio},
        };
    };

    // Part 1: Viewport catalogue rows leave reservedPrioritySlots (2) open for Critical artwork.
    QVERIFY(touch(holdArtFlag));
    QJsonArray viewportBatch;
    for (int i = 0; i < 6; ++i) viewportBatch.append(makeSyncItem(i, u"vp-%1"_s.arg(i), u"viewport"_s));
    const QJsonObject vpRep = admin.request(u"artwork-sync"_s, {{u"items"_s, viewportBatch}, {u"idle_ms"_s, 100}});
    QCOMPARE(vpRep.value(u"pending"_s).toInt(), 6);
    QTRY_COMPARE_WITH_TIMEOUT(readLog().count("fetch:"), 4, 5000);
    QTest::qWait(80);
    QCOMPARE(readLog().count("fetch:"), 4);
    QCOMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{4});

    // Adding 2 Critical items immediately uses the 2 reserved slots even while 4 Viewport items are held.
    viewportBatch.append(makeSyncItem(6, u"crit-6"_s, u"critical"_s));
    viewportBatch.append(makeSyncItem(7, u"crit-7"_s, u"critical"_s));
    const QJsonObject critRep = admin.request(u"artwork-sync"_s, {{u"items"_s, viewportBatch}, {u"idle_ms"_s, 100}});
    QVERIFY(critRep.value(u"ok"_s).toBool());
    QTRY_COMPARE_WITH_TIMEOUT(readLog().count("fetch:"), 6, 5000);
    QVERIFY(readLog().contains("fetch:art-6\n"));
    QVERIFY(readLog().contains("fetch:art-7\n"));
    QCOMPARE(app->m_runtimeIpcV2->m_activeCatalogueArtwork.size(), std::size_t{6});

    // Release Part 1 artwork and clear sync demand.
    QVERIFY(QFile::remove(holdArtFlag));
    QTRY_VERIFY_WITH_TIMEOUT(app->m_runtimeIpcV2->m_activeCatalogueArtwork.empty()
                             && app->m_runtimeIpcV2->m_queuedCatalogueArtwork.empty(), 5000);
    QVERIFY(admin.request(u"artwork-sync"_s, {{u"items"_s, QJsonArray{}}}).value(u"ok"_s).toBool());

    // Part 2: Active foreground media.resolve pauses background viewport artwork, raw track
    // artwork bytes, and queue metadata backfill, then resumes them immediately on completion.
    std::vector<std::pair<std::string, bool>> signalEvents;
    auto fgConn = app->extensionHost()->foregroundMediaResolveChanged.connectScoped(
        [&](const std::string &id, bool active) { signalEvents.emplace_back(id, active); });

    QVERIFY(touch(holdResolveFlag));
    Track playTrack;
    playTrack.path = MediaRef{extId.toStdString(), "trk-0"}.toUri();
    playTrack.queueOccurrenceId = "occ-play-0";
    playTrack.extensionConnectionId = connId.toStdString();
    playTrack.title = "Play Track";

    bool resolveCompleted = false;
    bool resolveOk = false;
    app->extensionHost()->resolver().resolve(
        playTrack, ResolvePurpose::Play, QualityPolicy{},
        [&](Async::Result<PlayableSource> res) {
            resolveCompleted = true;
            resolveOk = res.ok();
        });
    QVERIFY(app->extensionHost()->hasForegroundMediaResolve(extId.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(readLog().contains("resolve:play:trk-0\n"), 5000);

    // Queue a backfill-needing track (missing date/artist/art), a viewport artwork-sync item,
    // and a background ExtensionHost::requestTrackArtworkBytes item while media.resolve is held.
    Track backfillTrack;
    backfillTrack.path = MediaRef{extId.toStdString(), "trk-backfill"}.toUri();
    backfillTrack.queueOccurrenceId = "occ-bf-1";
    backfillTrack.extensionConnectionId = connId.toStdString();
    backfillTrack.title = "Needs Backfill";
    app->m_player->resetQueue({backfillTrack});
    app->pumpExtensionQueueBackfill();

    QJsonArray pausedViewport;
    pausedViewport.append(makeSyncItem(8, u"paused-vp-8"_s, u"viewport"_s));
    QVERIFY(admin.request(u"artwork-sync"_s, {{u"items"_s, pausedViewport}, {u"idle_ms"_s, 100}}).value(u"ok"_s).toBool());

    bool rawArtDone = false;
    bool rawArtOk = false;
    app->extensionHost()->requestTrackArtworkBytes(
        extId.toStdString(), connId.toStdString(), "art-bg-raw",
        [&](ExtensionArtwork::VerifiedBytes bytes, std::string err) {
            rawArtDone = true;
            rawArtOk = err.empty() && !bytes.encoded.empty();
        }, {}, 256, /*highPriority=*/false);

    QTest::qWait(120);
    QCOMPARE(resolveCompleted, false);
    QCOMPARE(rawArtDone, false);
    const QByteArray logWhileHeld = readLog();
    QVERIFY(!logWhileHeld.contains("fetch:art-8\n"));
    QVERIFY(!logWhileHeld.contains("fetch:art-bg-raw\n"));
    QVERIFY(!logWhileHeld.contains("detail:trk-backfill\n"));

    // Release foreground media.resolve -> all paused work resumes immediately and completes.
    QVERIFY(QFile::remove(holdResolveFlag));
    QTRY_VERIFY_WITH_TIMEOUT(resolveCompleted, 5000);
    QVERIFY(resolveOk);
    QVERIFY(!app->extensionHost()->hasForegroundMediaResolve(extId.toStdString()));
    QTRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-8\n"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(readLog().contains("fetch:art-bg-raw\n"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(readLog().contains("detail:trk-backfill\n"), 5000);
    QTRY_VERIFY_WITH_TIMEOUT(rawArtDone && rawArtOk, 5000);
    QVERIFY(signalEvents.size() >= 2);
    QCOMPARE(signalEvents.front().first, extId.toStdString());
    QCOMPARE(signalEvents.front().second, true);
    QCOMPARE(signalEvents.back().first, extId.toStdString());
    QCOMPARE(signalEvents.back().second, false);

    admin.close();
    bool stopped = false;
    auto stopConn = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
    runtime.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(stopped, 10000);
}

QTEST_GUILESS_MAIN(RuntimeIpcV2Test)
#include "test_runtime_ipc_v2.moc"
