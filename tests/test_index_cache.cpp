#include "search/IndexCache.h"

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

using namespace Search;

class TestIndexCache : public QObject {
    Q_OBJECT
private:
    static CacheSignature signature()
    {
        return {IndexCache::kFormatVersion, 7, 19, "db", "/isolated/library.sqlite", 42};
    }

    static SearchRecord record(int i)
    {
        SearchRecord r;
        r.title = "Title " + std::to_string(i);
        r.artistName = "Artist";
        r.albumArtistName = "Album artist";
        r.albumTitle = "Album";
        r.date = "2026";
        r.filename = "track-" + std::to_string(i) + ".flac";
        r.path = "/music/" + r.filename;
        r.normTitle = "title " + std::to_string(i);
        r.normArtist = "artist";
        r.normAlbumArtist = "album artist";
        r.normAlbum = "album";
        r.normFilename = r.filename;
        r.normPath = r.path;
        r.durationMs = 123456 + i;
        r.rating0To100 = i;
        r.sampleRateHz = 48000;
        r.bitrateKbps = 900;
        r.channels = 2;
        r.bitDepth = 24;
        r.codec = "flac";
        r.trackNumber = i + 1;
        r.discNumber = 2;
        r.fileMtime = 100000 + i;
        r.fileSize = 500000 + i;
        r.source = i % 2 ? TrackSource::Mpd : TrackSource::Local;
        return r;
    }

    static void equal(const SearchRecord &a, const SearchRecord &b)
    {
#define FIELD(name) QCOMPARE(a.name, b.name)
        FIELD(title); FIELD(artistName); FIELD(albumArtistName); FIELD(albumTitle);
        FIELD(date); FIELD(filename); FIELD(path); FIELD(normTitle); FIELD(normArtist);
        FIELD(normAlbumArtist); FIELD(normAlbum); FIELD(normFilename); FIELD(normPath);
        FIELD(durationMs); FIELD(rating0To100); FIELD(sampleRateHz); FIELD(bitrateKbps);
        FIELD(channels); FIELD(bitDepth); FIELD(codec); FIELD(trackNumber); FIELD(discNumber);
        FIELD(fileMtime); FIELD(fileSize); FIELD(source);
#undef FIELD
    }

    static QByteArray bytes(const QString &path)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) return {};
        return file.readAll();
    }

    static void readHeader(QDataStream &stream)
    {
        quint32 magic, version, fold;
        qint32 schema;
        QString id, dbPath, contentToken, generation, origin, scope;
        qint64 revision, catalogueRevision;
        stream >> magic >> version >> fold >> schema >> id >> dbPath >> revision
               >> contentToken >> generation >> origin >> scope >> catalogueRevision;
    }

    // The raw size of every chunk in a cache file, in order.
    static QVector<quint64> chunkRawSizes(const QString &path)
    {
        QDataStream s(bytes(path));
        s.setVersion(QDataStream::Qt_6_0);
        readHeader(s);
        quint64 total;
        s >> total;
        QVector<quint64> sizes;
        while (s.status() == QDataStream::Ok) {
            quint32 count = 0;
            s >> count;
            if (count == 0) break;
            quint64 raw = 0, compressed = 0;
            s >> raw >> compressed;
            s.skipRawData(static_cast<int>(compressed));
            sizes.push_back(raw);
        }
        return sizes;
    }

    static bool replace(const QString &path, const QByteArray &data)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly | QIODevice::Truncate)
            && file.write(data) == data.size();
    }

private slots:
    void stagedWritePublishesOnlyWhenAccepted()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = temp.filePath(QStringLiteral("index.cache"));
        const std::string pathStd = path.toStdString();
        QVERIFY(IndexCache::write(pathStd, signature(), {record(0)}));
        const auto original = bytes(path);
        {
            auto discarded = IndexCache::prepare(pathStd, signature(), {record(1)});
            QVERIFY(discarded);
            QCOMPARE(bytes(path), original);
        }
        QCOMPARE(bytes(path), original);
        QCOMPARE(QDir(temp.path()).entryList(QDir::Files).size(), 1);
        auto accepted = IndexCache::prepare(pathStd, signature(), {record(2)}, {}, {1});
        QVERIFY(accepted);
        QCOMPARE(bytes(path), original);
        QVERIFY(accepted->publish());
        QVERIFY(!accepted->publish());
        const auto loaded = IndexCache::read(pathStd);
        QVERIFY(loaded.ok);
        QCOMPARE(loaded.records.size(), std::size_t{1});
        equal(loaded.records.front(), record(2));
        QCOMPARE(QDir(temp.path()).entryList(QDir::Files).size(), 1);
    }

    void canceledPreparationPreservesPublishedCache()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = temp.filePath(QStringLiteral("index.cache"));
        const std::string pathStd = path.toStdString();
        QVERIFY(IndexCache::write(pathStd, signature(), {record(0)}));
        const auto original = bytes(path);
        int checks = 0;
        auto canceled = IndexCache::prepare(pathStd, signature(), {record(1), record(2)},
                                           [&checks] { return ++checks >= 3; }, {1});
        QVERIFY(!canceled);
        QCOMPARE(bytes(path), original);
        QCOMPARE(QDir(temp.path()).entryList(QDir::Files).size(), 1);
    }

    void roundTrip_data()
    {
        QTest::addColumn<int>("count");
        QTest::newRow("empty") << 0;
        QTest::newRow("partial") << 7;
        QTest::newRow("exact-multiple") << 6;
    }

    void roundTrip()
    {
        QFETCH(int, count);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const std::string pathStd = dir.filePath(QStringLiteral("index.cache")).toStdString();
        std::vector<SearchRecord> original;
        for (int i = 0; i < count; ++i) original.push_back(record(i));
        QVERIFY(IndexCache::write(pathStd, signature(), original, {3}));
        std::vector<SearchRecord> streamed;
        CacheSignature stored;
        QVERIFY(IndexCache::forEachRecord(pathStd, &stored,
            [&streamed](SearchRecord r) { streamed.push_back(std::move(r)); }, &signatureValue));
        QCOMPARE(stored, signature());
        QCOMPARE(streamed.size(), original.size());
        for (int i = 0; i < count; ++i) equal(streamed[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);
        std::vector<SearchRecord> ephemeral;
        QVERIFY(IndexCache::forEachRecord(pathStd, nullptr,
            [&ephemeral](SearchRecord r) { ephemeral.push_back(std::move(r)); },
            &signatureValue, IndexCache::ReadMode::Ephemeral));
        QCOMPARE(ephemeral.size(), original.size());
        for (int i = 0; i < count; ++i) equal(ephemeral[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);

        CacheSignature stale = signatureValue;
        ++stale.contentRevision;
        int staleRows = 0;
        QVERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&staleRows](SearchRecord) { ++staleRows; },
            &stale, IndexCache::ReadMode::Ephemeral));
        QCOMPARE(staleRows, 0);

        const auto loaded = IndexCache::read(pathStd);
        QVERIFY(loaded.ok);
        QCOMPARE(loaded.signature, signature());
        QCOMPARE(loaded.records.size(), original.size());
        for (int i = 0; i < count; ++i) equal(loaded.records[static_cast<std::size_t>(i)], original[static_cast<std::size_t>(i)]);
    }

    // Large records close a chunk by size before the record count is reached,
    // so no chunk grows toward the reader's per-chunk limit.
    void largeRecordsSplitBySize()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("large.cache"));
        const std::string pathStd = path.toStdString();
        std::vector<SearchRecord> original;
        for (int i = 0; i < 3; ++i) {
            SearchRecord r = record(i);
            r.title = std::string(3'000'000, static_cast<char>('a' + i));
            r.normTitle = r.title;
            original.push_back(std::move(r));
        }
        QVERIFY(IndexCache::write(pathStd, signature(), original));
        // Each record serializes to about 12 MB, so the first chunk must close
        // after one record although the default count limit is far higher.
        QDataStream s(bytes(path));
        s.setVersion(QDataStream::Qt_6_0);
        readHeader(s);
        quint64 total;
        quint32 firstCount;
        s >> total >> firstCount;
        QCOMPARE(s.status(), QDataStream::Ok);
        QCOMPARE(total, quint64(3));
        QCOMPARE(firstCount, quint32(1));
        const auto loaded = IndexCache::read(pathStd);
        QVERIFY(loaded.ok);
        QCOMPARE(loaded.records.size(), original.size());
        for (std::size_t i = 0; i < original.size(); ++i) equal(loaded.records[i], original[i]);
    }

    // A record that fits a chunk alone but not beside the previous one starts
    // a new chunk; only a record larger than a whole chunk is refused.
    void recordsSplitBeforeOverflow()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("split.cache"));
        const std::string pathStd = path.toStdString();
        const IndexCache::ChunkLimits limits{4096, 100'000, 100'000};
        std::vector<SearchRecord> records{record(0), record(1)};
        records[0].title = std::string(20'000, 'a');
        records[1].title = std::string(35'000, 'b');
        QVERIFY(IndexCache::write(pathStd, signature(), records, limits));
        const QVector<quint64> sizes = chunkRawSizes(path);
        QCOMPARE(sizes.size(), 2);
        for (const quint64 size : sizes) QVERIFY(size <= limits.maxBytes);
        const auto loaded = IndexCache::read(pathStd);
        QVERIFY(loaded.ok);
        QCOMPARE(loaded.records.size(), records.size());
        for (std::size_t i = 0; i < records.size(); ++i) equal(loaded.records[i], records[i]);

        records.push_back(record(2));
        records.back().title = std::string(60'000, 'c');
        QVERIFY(!IndexCache::write(pathStd, signature(), records, limits));
    }

    // The header's identity strings are bounded before they are decoded.
    void oversizedHeaderStringRejected()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("header.cache"));
        const std::string pathStd = path.toStdString();
        CacheSignature sig = signature();
        sig.databaseId = std::string(40'000, 'x');
        QVERIFY(!IndexCache::write(pathStd, sig, {record(0)}));

        QByteArray data;
        {
            QDataStream out(&data, QIODevice::WriteOnly);
            out.setVersion(QDataStream::Qt_6_0);
            out << quint32(0x4D5A5349) << sig.formatVersion << sig.foldVersion << sig.schemaVersion
                << QString::fromStdString(sig.databaseId) << QString::fromStdString(sig.databasePath) << qint64(sig.contentRevision)
                << quint64(0) << quint32(0);
        }
        QVERIFY(replace(path, data));
        QVERIFY(!IndexCache::read(pathStd).ok);
    }

    void corruption_data()
    {
        QTest::addColumn<QString>("kind");
        for (const char *name : {"truncated-chunk", "oversized-raw", "wrong-total",
                                 "missing-end", "trailing", "format-2"})
            QTest::newRow(name) << QString::fromLatin1(name);
    }

    void corruption()
    {
        QFETCH(QString, kind);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("index.cache"));
        const std::string pathStd = path.toStdString();
        std::vector<SearchRecord> records;
        for (int i = 0; i < 5; ++i) records.push_back(record(i));
        QVERIFY(IndexCache::write(pathStd, signature(), records, {2}));
        QByteArray data = bytes(path);
        QVERIFY(!data.isEmpty());
        QDataStream s(data);
        s.setVersion(QDataStream::Qt_6_0);
        readHeader(s);
        quint64 total;
        const qsizetype totalOffset = s.device()->pos();
        s >> total;
        const qsizetype chunkOffset = s.device()->pos();
        quint32 count;
        s >> count;
        const qsizetype rawOffset = s.device()->pos();
        if (kind == QStringLiteral("truncated-chunk")) data.truncate(data.size() / 2);
        else if (kind == QStringLiteral("oversized-raw")) {
            QDataStream out(&data, QIODevice::ReadWrite);
            out.setVersion(QDataStream::Qt_6_0);
            out.device()->seek(rawOffset);
            out << quint64(65ull * 1024 * 1024);
        } else if (kind == QStringLiteral("wrong-total")) {
            QDataStream out(&data, QIODevice::ReadWrite);
            out.setVersion(QDataStream::Qt_6_0);
            out.device()->seek(totalOffset);
            out << quint64(total + 1);
        } else if (kind == QStringLiteral("missing-end")) data.chop(sizeof(quint32));
        else if (kind == QStringLiteral("trailing")) data.append('x');
        else if (kind == QStringLiteral("format-2")) {
            QDataStream out(&data, QIODevice::ReadWrite);
            out.setVersion(QDataStream::Qt_6_0);
            out.device()->seek(sizeof(quint32));
            out << quint32(2);
        }
        QVERIFY(chunkOffset > totalOffset);
        QVERIFY(replace(path, data));
        int internedRows = 0;
        QVERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&internedRows](SearchRecord) { ++internedRows; }));
        int ephemeralRows = 0;
        QVERIFY(!IndexCache::forEachRecord(pathStd, nullptr,
            [&ephemeralRows](SearchRecord) { ++ephemeralRows; },
            nullptr, IndexCache::ReadMode::Ephemeral));
        QCOMPARE(ephemeralRows, internedRows);
        QVERIFY(!IndexCache::read(pathStd).ok);
    }

private:
    const CacheSignature signatureValue = signature();
};

QTEST_GUILESS_MAIN(TestIndexCache)
#include "test_index_cache.moc"
