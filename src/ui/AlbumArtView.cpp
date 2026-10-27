#include "ui/AlbumArtView.h"
#include "ui/AsyncUiWork.h"

#include <QFrame>
#include <QIcon>
#include <QImageReader>
#include <QPixmap>
#include <QResizeEvent>

#include <algorithm>

namespace {
// A cover stays resident at the size the widest box can show, bounded so a
// full-resolution source does not hold tens of megabytes.
constexpr int kMaximumDecodeEdge = 1024;
constexpr int kMinimumDecodeEdge = 256;
// Successive resizes while a splitter is dragged redraw once, not per pixel.
constexpr int kResizeCoalesceMs = 40;

int decodeEdge(const QSize &targetPixels)
{
    return std::clamp(std::max(targetPixels.width(), targetPixels.height()), kMinimumDecodeEdge, kMaximumDecodeEdge);
}
}

AlbumArtView::AlbumArtView(QWidget *parent)
    : QLabel(parent)
{
    setAlignment(Qt::AlignCenter);
    setFrameShape(QFrame::StyledPanel);
    setScaledContents(false);
    m_updateTimer.setSingleShot(true);
    m_updateTimer.setInterval(kResizeCoalesceMs);
    connect(&m_updateTimer, &QTimer::timeout, this, &AlbumArtView::updateScaledPixmap);
}

void AlbumArtView::setSourcePath(const QString &path)
{
    if (m_sourcePath == path && !m_sourceImage.isNull()) return;
    ++m_sourceRevision;
    ++m_scaleRevision;
    ++m_decodeRevision;
    m_sourcePath = path;
    m_sourceImage = {};
    m_decodedEdge = 0;
    m_scaledImages.clear();
    if (path.isEmpty()) return;
    if (isSvgPath()) updateScaledPixmap();
    else decodePath();
}

void AlbumArtView::setSourceImage(const QImage &image)
{
    ++m_sourceRevision;
    ++m_scaleRevision;
    ++m_decodeRevision;
    m_scaledImages.clear();
    m_sourceImage = image;
    m_sourcePath.clear();
    m_decodedEdge = 0;
    updateScaledPixmap();
}

void AlbumArtView::resizeEvent(QResizeEvent *event)
{
    QLabel::resizeEvent(event);
    m_updateTimer.start();
}

bool AlbumArtView::isSvgPath() const
{
    return m_sourcePath.endsWith(QStringLiteral(".svg"), Qt::CaseInsensitive);
}

QSize AlbumArtView::devicePixelTarget() const
{
    const QSize target = contentsRect().size();
    const qreal dpr = devicePixelRatioF();
    return QSize(qRound(target.width() * dpr), qRound(target.height() * dpr));
}

void AlbumArtView::decodePath()
{
    if (m_sourcePath.isEmpty() || isSvgPath()) return;
    const quint64 revision = m_sourceRevision;
    const quint64 decodeRevision = ++m_decodeRevision;
    const QString path = m_sourcePath;
    const int edge = decodeEdge(devicePixelTarget());
    m_decodedEdge = edge;
    AsyncUiWork::run(this, [path, edge] {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        const QSize sourceSize = reader.size();
        if (sourceSize.isValid() && sourceSize.width() > 0 && sourceSize.height() > 0) {
            reader.setScaledSize(sourceSize.scaled(edge, edge, Qt::KeepAspectRatio));
        }
        return reader.read();
    }, [this, revision, decodeRevision](QImage image) {
        if (revision != m_sourceRevision || decodeRevision != m_decodeRevision) return;
        m_sourceImage = std::move(image);
        m_scaledImages.clear();
        if (m_sourceImage.isNull()) {
            m_decodedEdge = 0;
            setPixmap({});
            return;
        }
        updateScaledPixmap();
    });
}

void AlbumArtView::updateScaledPixmap()
{
    const QSize target = contentsRect().size();
    if (target.width() <= 0 || target.height() <= 0) {
        setPixmap({});
        return;
    }

    const qreal dpr = devicePixelRatioF();
    const QSize pxTarget(qRound(target.width() * dpr), qRound(target.height() * dpr));

    // Vector art is rasterized at the box it fills, so it stays sharp at any
    // size and costs one small render per redraw.
    if (isSvgPath() && m_sourceImage.isNull()) {
        const QIcon icon(m_sourcePath);
        if (icon.isNull()) {
            setPixmap({});
            return;
        }
        setPixmap(icon.pixmap(target, dpr));
        return;
    }

    const quint64 revision = ++m_scaleRevision;
    if (m_sourceImage.isNull()) return;
    if (!m_sourcePath.isEmpty() && decodeEdge(pxTarget) > m_decodedEdge) decodePath();
    auto apply = [this, dpr](const QImage &image) {
        QPixmap pixmap = QPixmap::fromImage(image);
        pixmap.setDevicePixelRatio(dpr);
        setPixmap(pixmap);
    };
    if (m_scaledImages.contains(pxTarget)) { apply(m_scaledImages.value(pxTarget)); return; }
    const QImage source = m_sourceImage;
    AsyncUiWork::run(this, [source, pxTarget] {
        return source.scaled(pxTarget, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }, [this, revision, pxTarget, apply](QImage image) {
        if (revision != m_scaleRevision) return;
        if (m_scaledImages.size() >= 4) m_scaledImages.clear();
        m_scaledImages.insert(pxTarget, image);
        apply(image);
    });
}
