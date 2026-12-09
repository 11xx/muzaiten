#include "scanner/ArtworkCache.h"
#include "ui/AlbumGrid.h"
#include "ui/MusicExplorerView.h"

#include <QApplication>
#include <QDir>
#include <QImage>
#include <QScrollBar>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

namespace {
QVector<Album> albumsWithCovers(const QTemporaryDir &root)
{
    QVector<Album> albums;
    for (const QString &title : {QStringLiteral("One"), QStringLiteral("Two"), QStringLiteral("Three")}) {
        const QString directory = root.filePath(title);
        QDir().mkpath(directory);
        QImage cover(900, 900, QImage::Format_RGB32);
        cover.fill(qRgb(40, 90, 160));
        if (!cover.save(directory + QStringLiteral("/cover.png"))) return {};
        Album album;
        album.title = title;
        album.albumArtistName = QStringLiteral("Artist");
        album.trackCount = 1;
        album.representativeDir = directory;
        albums.append(album);
    }
    return albums;
}

std::unique_ptr<ArtworkCache> openCache(const QTemporaryDir &root)
{
    return std::make_unique<ArtworkCache>(root.filePath(QStringLiteral("artwork.sqlite")),
                                          ArtworkRetentionLimits{.payloadBytes = 64 * 1024 * 1024, .rows = 100,
                                                                 .fileBytes = 96 * 1024 * 1024});
}

QList<QSize> deliveredSizes(const QSignalSpy &ready, const QString &prefix)
{
    QList<QSize> sizes;
    for (const QList<QVariant> &reply : ready) {
        if (reply.at(0).toString().startsWith(prefix)) sizes.append(reply.at(1).value<ArtworkImage>().size());
    }
    return sizes;
}
} // namespace

class ViewArtworkSizeTest final : public QObject {
    Q_OBJECT
private slots:
    // Claim: an album grid tile requests and receives a cover at its drawn
    // size in device pixels on the ladder (176 px tiles: 192 px at 1x, 384 px
    // at 2x). Rejects a grid that receives the now-playing resolution
    // (artwork.size, 1024 px by default) whatever it draws.
    void albumGridReceivesCoversAtItsTileSize()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QVector<Album> albums = albumsWithCovers(root);
        QCOMPARE(albums.size(), 3);
        auto cache = openCache(root);
        QSignalSpy ready(cache.get(), &ArtworkCache::artworkReady);
        AlbumGrid grid;
        grid.setFixedSize(700, 360);
        grid.setArtworkCache(cache.get());
        grid.show();
        QVERIFY(QTest::qWaitForWindowExposed(&grid));
        grid.setAlbums(albums, false);
        const qreal dpr = grid.devicePixelRatioF();
        QVERIFY2(dpr == 1.0 || dpr == 2.0, qPrintable(QString::number(dpr)));
        const int expected = dpr == 2.0 ? 384 : 192;
        QCOMPARE(grid.artworkRequestSize(), expected);
        QTRY_COMPARE_WITH_TIMEOUT(deliveredSizes(ready, QString()).size(), 3, 10000);
        for (const QSize &size : deliveredSizes(ready, QString())) QCOMPARE(size, QSize(expected, expected));
    }

    // Claim: Music Explorer cards receive covers at their own ladder size,
    // not the now-playing resolution.
    void musicExplorerReceivesCoversAtItsCardSize()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        const QVector<Album> albums = albumsWithCovers(root);
        auto cache = openCache(root);
        QSignalSpy ready(cache.get(), &ArtworkCache::artworkReady);
        MusicExplorerView view;
        view.resize(720, 640);
        view.setArtworkCache(cache.get());
        view.show();
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.setAlbums(albums);
        const int expected = view.artworkRequestSize();
        QVERIFY2(expected >= 192 && expected <= 2 * 384, qPrintable(QString::number(expected)));
        QTRY_VERIFY_WITH_TIMEOUT(deliveredSizes(ready, QStringLiteral("musicExplorer:")).size() >= 3, 10000);
        for (const QSize &size : deliveredSizes(ready, QStringLiteral("musicExplorer:"))) {
            QCOMPARE(size, QSize(expected, expected));
        }
        QVERIFY(view.residentArtworkBytes() > 0);
        view.releaseArtwork();
        QCOMPARE(view.residentArtworkBytes(), qint64(0));
        ready.clear();
        view.reloadArtwork();
        QTRY_VERIFY_WITH_TIMEOUT(deliveredSizes(ready, QStringLiteral("musicExplorer:")).size() >= 3, 10000);
        QVERIFY(view.residentArtworkBytes() > 0);
    }

    // Claim: AlbumGrid strictly enforces its decoded thumbnail byte budget via
    // LRU eviction, reloads evicted covers when scrolled back into view, and
    // drops all resident pixmaps on releaseArtwork() (window minimize).
    void albumGridEnforcesArtworkLruBudgetAndReleaseReload()
    {
        QTemporaryDir root;
        QVERIFY(root.isValid());
        QVector<Album> albums;
        for (int i = 0; i < 8; ++i) {
            const QString title = QStringLiteral("Album %1").arg(i, 2, 10, QLatin1Char('0'));
            const QString directory = root.filePath(title);
            QVERIFY(QDir().mkpath(directory));
            QImage cover(512, 512, QImage::Format_RGB32);
            cover.fill(qRgb(20 + i * 25, 80, 200 - i * 15));
            QVERIFY(cover.save(directory + QStringLiteral("/cover.png")));
            Album album;
            album.title = title;
            album.albumArtistName = QStringLiteral("Artist");
            album.date = QString::number(2020 - i);
            album.trackCount = 1;
            album.representativeDir = directory;
            albums.append(album);
        }

        auto cache = openCache(root);
        AlbumGrid grid;
        QCOMPARE(grid.artworkMemoryBudgetBytes(), AlbumGrid::kDefaultArtworkMemoryBudgetBytes);
        QCOMPARE(AlbumGrid::kDefaultArtworkMemoryBudgetBytes, qint64(64) * 1024 * 1024);

        grid.setFixedSize(240, 320); // 1 column, ~1 visible row at a time
        grid.setArtworkCache(cache.get());
        grid.show();
        QVERIFY(QTest::qWaitForWindowExposed(&grid));

        grid.setAlbums(albums, false);
        const qint64 tileBytes = qint64(grid.artworkRequestSize()) * grid.artworkRequestSize() * 4;
        const qint64 tightBudget = tileBytes * 2 + tileBytes / 2; // strictly fits at most 2 decoded covers
        grid.setArtworkMemoryBudgetBytes(tightBudget);

        QTRY_VERIFY_WITH_TIMEOUT(grid.residentArtworkCount() == 2, 10000);
        QVERIFY2(grid.residentArtworkBytes() <= tightBudget,
                 qPrintable(QStringLiteral("resident=%1 budget=%2").arg(grid.residentArtworkBytes()).arg(tightBudget)));
        QCOMPARE(grid.residentArtworkCount(), 2);

        // Scroll to the bottom so later albums load and evict earlier off-viewport rows.
        QSignalSpy scrolledReady(cache.get(), &ArtworkCache::artworkReady);
        grid.verticalScrollBar()->setValue(grid.verticalScrollBar()->maximum());
        QTRY_VERIFY_WITH_TIMEOUT(scrolledReady.size() >= 1, 10000);
        QVERIFY2(grid.residentArtworkBytes() <= tightBudget,
                 qPrintable(QStringLiteral("resident=%1 budget=%2").arg(grid.residentArtworkBytes()).arg(tightBudget)));
        QVERIFY(grid.residentArtworkCount() <= 2);

        // Scroll back to top: evicted top rows must lazily re-request and reload.
        scrolledReady.clear();
        grid.verticalScrollBar()->setValue(0);
        QTRY_VERIFY_WITH_TIMEOUT(scrolledReady.size() >= 1, 10000);
        QVERIFY(grid.residentArtworkBytes() <= tightBudget);

        // Window-minimize release drops resident artwork to 0; reload brings it back.
        grid.releaseArtwork();
        QCOMPARE(grid.residentArtworkBytes(), qint64(0));
        QCOMPARE(grid.residentArtworkCount(), 0);
        scrolledReady.clear();
        grid.reloadArtwork();
        QTRY_VERIFY_WITH_TIMEOUT(grid.residentArtworkCount() >= 1 && scrolledReady.size() >= 1, 10000);
        QVERIFY(grid.residentArtworkBytes() <= tightBudget);
    }
};

QTEST_MAIN(ViewArtworkSizeTest)
#include "test_view_artwork_size.moc"
