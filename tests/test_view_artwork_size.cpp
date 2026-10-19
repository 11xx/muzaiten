#include "scanner/ArtworkCache.h"
#include "ui/AlbumGrid.h"
#include "ui/MusicExplorerView.h"

#include <QApplication>
#include <QDir>
#include <QImage>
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
        if (reply.at(0).toString().startsWith(prefix)) sizes.append(reply.at(1).value<QImage>().size());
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
    }
};

QTEST_MAIN(ViewArtworkSizeTest)
#include "test_view_artwork_size.moc"
