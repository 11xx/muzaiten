#pragma once

#include <QApplication>
#include <QBrush>
#include <QFont>
#include <QHeaderView>
#include <QPalette>
#include <QString>
#include <QVariant>

#include "ui/PanelBorderStyle.h"

#include <algorithm>
#include <cmath>

enum class HeaderLabelTone {
    Default,
    Muted,
};

struct HeaderLabelStyle {
    QFont::Weight fontWeight = QFont::Normal;
    bool hasFontWeight = false;
    HeaderLabelTone tone = HeaderLabelTone::Default;
    double contrastBoost = 0.0;
};

struct HeaderViewStyle {
    HeaderLabelStyle labels;
    bool bottomBorderVisible = true;
};

inline QColor blendHeaderColor(const QColor &from, const QColor &to, double amount)
{
    amount = std::clamp(amount, 0.0, 1.0);
    return QColor(static_cast<int>(std::lround(from.red() + (to.red() - from.red()) * amount)),
                  static_cast<int>(std::lround(from.green() + (to.green() - from.green()) * amount)),
                  static_cast<int>(std::lround(from.blue() + (to.blue() - from.blue()) * amount)),
                  static_cast<int>(std::lround(from.alpha() + (to.alpha() - from.alpha()) * amount)));
}

inline QBrush headerLabelBrush(const QPalette &palette, const HeaderLabelStyle &style)
{
    switch (style.tone) {
    case HeaderLabelTone::Default:
        return palette.brush(QPalette::Text);
    case HeaderLabelTone::Muted: {
        const QColor muted = palette.color(QPalette::Disabled, QPalette::Text);
        const QColor normal = palette.color(QPalette::Text);
        return QBrush(blendHeaderColor(muted, normal, style.contrastBoost));
    }
    }

    return palette.brush(QPalette::Text);
}

inline QVariant headerLabelStyleData(int role, const HeaderLabelStyle &style)
{
    switch (role) {
    case Qt::FontRole: {
        if (!style.hasFontWeight) {
            return {};
        }

        QFont font = QApplication::font("QHeaderView");
        font.setWeight(style.fontWeight);
        return font;
    }
    case Qt::ForegroundRole:
        if (style.tone == HeaderLabelTone::Default) {
            return {};
        }
        return headerLabelBrush(QApplication::palette(), style);
    default:
        return {};
    }
}

inline QString headerViewStyleSheet(const HeaderViewStyle &style, const QWidget *header)
{
    if (style.bottomBorderVisible) {
        return {};
    }

    return QStringLiteral(
        "QHeaderView {"
        "  border: 0;"
        "}"
        "QHeaderView::section {"
        "  background: palette(button);"
        "  border-style: solid;"
        "  border-width: 0 1px 0 0;"
        "  border-color: %1;"
        "  padding: 0 4px;"
        "}"
        "QHeaderView::section:last {"
        "  border-right-width: 0;"
        "}").arg(panelSeparatorColorCss(header));
}

inline QString headerViewStyleSheet(const HeaderViewStyle &style)
{
    return headerViewStyleSheet(style, nullptr);
}

inline void applyHeaderViewStyle(QHeaderView *header, const HeaderViewStyle &style, bool force = false)
{
    if (header == nullptr) {
        return;
    }

    const QString styleSheet = headerViewStyleSheet(style, header);
    if (force || header->styleSheet() != styleSheet) {
        if (force && header->styleSheet() == styleSheet) {
            header->setStyleSheet(QString());
        }
        header->setStyleSheet(styleSheet);
    }
}
