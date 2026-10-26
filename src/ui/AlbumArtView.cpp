#include "ui/AlbumArtView.h"
#include "ui/AsyncUiWork.h"

#include <QFrame>
#include <QIcon>
#include <QImageReader>
#include <QPixmap>
#include <QResizeEvent>

AlbumArtView::AlbumArtView(QWidget *parent)
    : QLabel(parent)
{
    setAlignment(Qt::AlignCenter);
    setFrameShape(QFrame::StyledPanel);
    setScaledContents(false);
}

void AlbumArtView::setSourcePath(const QString &path)
{
    if (m_sourcePath == path && !m_sourceImage.isNull()) return;
    const quint64 revision = ++m_sourceRevision;
    ++m_scaleRevision;
    m_sourcePath = path;
    m_sourceImage = {};
    m_scaledImages.clear();
    if (path.isEmpty()) return;
    AsyncUiWork::run(this, [path] {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        return reader.read();
    }, [this, revision](QImage image) {
        if (revision != m_sourceRevision) return;
        m_sourceImage = std::move(image);
        updateScaledPixmap();
    });
}

void AlbumArtView::setSourceImage(const QImage &image)
{
    ++m_sourceRevision;
    ++m_scaleRevision;
    m_scaledImages.clear();
    m_sourceImage = image;
    m_sourcePath.clear();
    updateScaledPixmap();
}

void AlbumArtView::resizeEvent(QResizeEvent *event)
{
    QLabel::resizeEvent(event);
    updateScaledPixmap();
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

    const quint64 revision = ++m_scaleRevision;
    if (m_sourceImage.isNull()) return;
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
