#pragma once

#include <QImage>
#include <QHash>
#include <QLabel>
#include <QTimer>

class AlbumArtView final : public QLabel {
    Q_OBJECT

public:
    explicit AlbumArtView(QWidget *parent = nullptr);

    void setSourcePath(const QString &path);
    void setSourceImage(const QImage &image);

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void updateScaledPixmap();
    void decodePath();
    QSize devicePixelTarget() const;
    bool isSvgPath() const;

    QString m_sourcePath;
    QImage m_sourceImage;
    QHash<QSize, QImage> m_scaledImages;
    QTimer m_updateTimer;
    // Largest edge m_sourceImage holds, in device pixels. A target beyond it
    // decodes the path again instead of upscaling the resident image.
    int m_decodedEdge = 0;
    quint64 m_sourceRevision = 0;
    quint64 m_scaleRevision = 0;
    quint64 m_decodeRevision = 0;
};
