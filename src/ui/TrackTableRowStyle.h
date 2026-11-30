#pragma once

#include <QColor>
#include <QPalette>
#include <QString>
#include <QStyleOptionViewItem>

enum class ArtworkFitMode {
    Fit,
    FillCell,
    FillHorizontal,
    FillVertical,
};

inline QString artworkFitModeToString(ArtworkFitMode mode)
{
    switch (mode) {
    case ArtworkFitMode::Fit:
        return QStringLiteral("fit");
    case ArtworkFitMode::FillCell:
        return QStringLiteral("fillCell");
    case ArtworkFitMode::FillHorizontal:
        return QStringLiteral("fillHorizontal");
    case ArtworkFitMode::FillVertical:
        return QStringLiteral("fillVertical");
    }
    return QStringLiteral("fit");
}

inline ArtworkFitMode artworkFitModeFromString(const QString &value, ArtworkFitMode fallback = ArtworkFitMode::Fit)
{
    if (value == QLatin1String("fit")) return ArtworkFitMode::Fit;
    if (value == QLatin1String("fillCell") || value == QLatin1String("fill")) return ArtworkFitMode::FillCell;
    if (value == QLatin1String("fillHorizontal")) return ArtworkFitMode::FillHorizontal;
    if (value == QLatin1String("fillVertical")) return ArtworkFitMode::FillVertical;
    return fallback;
}

struct TrackTableRowStyle {
    bool enabled = false;
    QColor primary;
    QColor alternate;
    QColor hover;
    QColor playing;
    QColor selected;
    QColor inactiveSelected;
    QColor text;
    QColor selectedText;
};

inline QColor trackTableRowBaseFill(const TrackTableRowStyle &style, const QStyleOptionViewItem &option, int row)
{
    if (style.enabled) {
        return row % 2 == 1 ? style.alternate : style.primary;
    }
    return row % 2 == 1 ? option.palette.color(QPalette::AlternateBase) : option.palette.color(QPalette::Base);
}
