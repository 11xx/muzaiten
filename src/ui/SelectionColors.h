#pragma once

#include <QAbstractItemView>
#include <QApplication>
#include <QColor>
#include <QPalette>
#include <QStyleOptionViewItem>
#include <QVariant>
#include <QWidget>

namespace SelectionColors {

inline bool isActiveMainPanel(const QWidget *widget)
{
    const QWidget *focused = QApplication::focusWidget();
    for (const QWidget *current = widget; current != nullptr; current = current->parentWidget()) {
        const bool focusInsideCurrent = focused != nullptr && current->isAncestorOf(focused);
        const bool currentInsideFocusedView = focused != nullptr && qobject_cast<const QAbstractItemView *>(focused) != nullptr
            && focused->isAncestorOf(current);
        if (current->hasFocus() || focusInsideCurrent || currentInsideFocusedView) {
            return true;
        }
        const QVariant active = current->property("mainPanelActive");
        if (active.isValid()) {
            return active.toBool();
        }
    }
    return widget != nullptr && widget->hasFocus();
}

// Alpha used to dim the selection highlight of an out-of-focus main panel.
inline constexpr int kInactiveHighlightAlpha = 36;

inline QColor selectedFill(const QStyleOptionViewItem &option)
{
    QColor color = option.palette.color(QPalette::Highlight);
    if (!isActiveMainPanel(option.widget)) {
        color.setAlpha(kInactiveHighlightAlpha);
    }
    return color;
}

// Alpha for a highlight that has to read as a present, deliberate selection
// rather than a remembered one: the menu entry under the cursor, and anything
// else a theme would otherwise mark in a flat grey of its own.
inline constexpr int kSoftHighlightAlpha = 96;

// Opaque equivalent of the translucent selectedFill, for views that paint their
// own selection background through the palette Highlight role (e.g. QTableView)
// rather than deferring entirely to the item delegate. Blending the highlight
// over the base matches the dimmed look the delegate draws for list views.
inline QColor dimmedHighlight(const QColor &base, const QColor &highlight, int alpha = kInactiveHighlightAlpha)
{
    const qreal a = alpha / 255.0;
    return QColor(qRound(base.red() * (1 - a) + highlight.red() * a),
                  qRound(base.green() * (1 - a) + highlight.green() * a),
                  qRound(base.blue() * (1 - a) + highlight.blue() * a));
}

inline QColor selectedText(const QStyleOptionViewItem &option)
{
    return isActiveMainPanel(option.widget)
        ? option.palette.color(QPalette::HighlightedText)
        : option.palette.color(QPalette::Text);
}

inline void applySelectedPalette(QStyleOptionViewItem *option)
{
    if (option == nullptr) {
        return;
    }

    const QColor fill = selectedFill(*option);
    const QColor text = selectedText(*option);
    for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        option->palette.setColor(group, QPalette::Highlight, fill);
        option->palette.setColor(group, QPalette::HighlightedText, text);
        option->palette.setColor(group, QPalette::Text, text);
    }
}

// Refined translucent table row highlights: lighter blue selection and playing
// tints with high-contrast base text in both light and dark themes.
inline QColor tableSelectedFill(const QPalette &pal, bool active)
{
    QColor color = pal.color(QPalette::Highlight);
    color.setAlpha(active ? 62 : 28);
    return color;
}

inline QColor tableSelectedFill(const QStyleOptionViewItem &option)
{
    return tableSelectedFill(QApplication::palette(), isActiveMainPanel(option.widget));
}

inline QColor tableHoverFill(const QPalette &pal)
{
    QColor color = pal.color(QPalette::Highlight);
    color.setAlpha(22);
    return color;
}

inline QColor tableHoverFill(const QStyleOptionViewItem &option)
{
    Q_UNUSED(option);
    return tableHoverFill(QApplication::palette());
}

inline QColor tablePlayingFill(const QStyleOptionViewItem &option)
{
    Q_UNUSED(option);
    QColor color = QApplication::palette().color(QPalette::Highlight);
    color.setAlpha(42);
    return color;
}

inline QColor tableSelectedText(const QPalette &pal)
{
    return pal.color(QPalette::Text);
}

inline QColor tableSelectedText(const QStyleOptionViewItem &option)
{
    return tableSelectedText(option.palette);
}

inline void applyTableSelectedPalette(QStyleOptionViewItem *option)
{
    if (option == nullptr) {
        return;
    }
    const QColor fill = tableSelectedFill(*option);
    const QColor text = tableSelectedText(*option);
    for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
        option->palette.setColor(group, QPalette::Highlight, fill);
        option->palette.setColor(group, QPalette::HighlightedText, text);
        option->palette.setColor(group, QPalette::Text, text);
    }
}

} // namespace SelectionColors
