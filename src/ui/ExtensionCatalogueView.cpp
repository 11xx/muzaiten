#include "ui/ExtensionCatalogueView.h"
#include "ui/CatalogueTrackTable.h"
#include "ui/ExtensionCoverRegistry.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/SelectionColors.h"
#include "ui/SmoothScroller.h"

#include "core/MediaRef.h"
#include "core/TrackDisplay.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ServiceRouting.h"
#include "runtime/CoreClient.h"
#include "scanner/ArtworkCache.h"

#include <QAccessible>
#include <QApplication>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLoggingCategory>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTextCharFormat>
#include <QTextLayout>
#include <QTextOption>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <functional>
#include <numeric>

using namespace Qt::StringLiterals;
using namespace ExtensionCatalogue;

namespace {
Q_LOGGING_CATEGORY(catalogueArtworkLog, "muzaiten.catalogue.artwork", QtWarningMsg)

enum CatalogueItemRoles {
    RoleRowIndex = Qt::UserRole,
    RoleTitle = Qt::UserRole + 1,
    RoleSubtitle = Qt::UserRole + 2,
    RoleDuration = Qt::UserRole + 3,
    RolePlayable = Qt::UserRole + 4,
    RoleGridMode = Qt::UserRole + 5
};

constexpr int kMinGridCoverSide = 72;
constexpr int kMaxGridCoverSide = 240;
constexpr int kDefaultGridCoverSide = 152;
constexpr int kGridCoverStep = 12;

constexpr int kMinListRowH = 18;
constexpr int kMaxListRowH = 64;
constexpr int kDefaultListRowH = 48;
constexpr int kListRowStep = 2;

constexpr qint64 kTabCacheIdleTtlMs = 60LL * 60LL * 1000LL;
constexpr int kMaxCachedTabs = 24;

constexpr QLatin1StringView kSettingTableSettings("extensionCatalogue.tableSettings");
constexpr QLatin1StringView kSettingGridCoverSide("extensionCatalogue.gridCoverSide");
constexpr QLatin1StringView kSettingListRowHeight("extensionCatalogue.listRowHeight");
constexpr QLatin1StringView kSettingFoldedSections("extensionCatalogue.foldedSections");
constexpr QLatin1StringView kSettingHiddenSections("extensionCatalogue.hiddenSections");
constexpr QLatin1StringView kSettingDestTabs("extensionCatalogue.destTabs");

int gridCardWidth(int coverSide) { return coverSide + 20; }
int gridCardHeight(int coverSide) { return coverSide + 72; }

QString normalizeInlineBulletForPaint(const QString &text)
{
    if (!text.contains(QChar(0x2022))) return text;
    QString out = text;
    for (int i = 1; i + 1 < out.size(); ++i) {
        if (out.at(i) == QChar(0x2022) && out.at(i - 1).isSpace() && out.at(i + 1).isSpace()) {
            out[i] = QChar(0x00B7);
        }
    }
    return out;
}

bool containsDotSeparator(const QString &text)
{
    return text.contains(QChar(0x00B7)) || text.contains(QChar(0x2022));
}

void drawTextWithMutedDots(QPainter *painter, const QRect &rect, const QFontMetrics &fm,
                           const QString &rawText, const QColor &textCol, const QColor &dotCol,
                           int secondaryStart = -1, const QColor &secondaryCol = {})
{
    const QString display = normalizeInlineBulletForPaint(rawText);
    const QString elided = fm.elidedText(display, Qt::ElideRight, rect.width());
    const bool hasSecondary = secondaryStart >= 0 && secondaryStart < elided.size() && secondaryCol.isValid();
    if (!containsDotSeparator(elided) && !hasSecondary) {
        painter->setPen(textCol);
        painter->drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, elided);
        return;
    }

    QTextLayout layout(elided, painter->font());
    QList<QTextLayout::FormatRange> formats;
    if (hasSecondary) {
        QTextCharFormat secFmt;
        secFmt.setForeground(secondaryCol);
        formats.append({secondaryStart, static_cast<int>(elided.size()) - secondaryStart, secFmt});
    }
    QTextCharFormat dotFmt;
    dotFmt.setForeground(dotCol);
    for (int i = 0; i < elided.size(); ++i) {
        if (elided.at(i) == QChar(0x00B7) || elided.at(i) == QChar(0x2022)) {
            formats.append({i, 1, dotFmt});
        }
    }
    layout.setFormats(formats);
    layout.beginLayout();
    QTextLine line = layout.createLine();
    if (line.isValid()) {
        line.setLineWidth(std::max(1, rect.width()));
        line.setPosition(QPointF(0.0, 0.0));
    }
    layout.endLayout();
    const qreal y = rect.top() + (rect.height() - (line.isValid() ? line.height() : fm.height())) * 0.5;
    painter->setPen(textCol);
    layout.draw(painter, QPointF(rect.left(), y));
}

class MutedDotLabel final : public QLabel {
public:
    explicit MutedDotLabel(QString text = {}, qreal textAlpha = 0.68, qreal dotAlphaFactor = 0.42,
                           QWidget *parent = nullptr)
        : QLabel(parent), m_textAlpha(textAlpha), m_dotAlphaFactor(dotAlphaFactor)
    {
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        setText(std::move(text));
    }

protected:
    void paintEvent(QPaintEvent *event) override
    {
        Q_UNUSED(event);
        const QString raw = text();
        if (raw.isEmpty()) return;

        const QString display = normalizeInlineBulletForPaint(raw);
        QPainter p(this);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        const QRect cr = contentsRect();

        QColor textCol = QApplication::palette(this).color(QPalette::WindowText);
        textCol.setAlphaF(static_cast<float>(textCol.alphaF() * m_textAlpha));
        QColor dotCol = textCol;
        dotCol.setAlphaF(static_cast<float>(textCol.alphaF() * m_dotAlphaFactor));

        QTextLayout layout(display, font());
        QTextOption opt;
        opt.setAlignment(alignment());
        opt.setWrapMode(wordWrap() ? QTextOption::WrapAtWordBoundaryOrAnywhere : QTextOption::NoWrap);
        layout.setTextOption(opt);

        QList<QTextLayout::FormatRange> formats;
        QTextCharFormat dotFmt;
        dotFmt.setForeground(dotCol);
        for (int i = 0; i < display.size(); ++i) {
            if (display.at(i) == QChar(0x00B7) || display.at(i) == QChar(0x2022)) {
                formats.append({i, 1, dotFmt});
            }
        }
        layout.setFormats(formats);

        layout.beginLayout();
        qreal y = 0.0;
        const qreal lineW = std::max<qreal>(1.0, cr.width());
        while (true) {
            QTextLine line = layout.createLine();
            if (!line.isValid()) break;
            line.setLineWidth(lineW);
            line.setPosition(QPointF(0.0, y));
            y += line.height();
        }
        layout.endLayout();

        qreal yOffset = 0.0;
        if (alignment().testFlag(Qt::AlignVCenter)) {
            yOffset = std::max<qreal>(0.0, (cr.height() - y) * 0.5);
        } else if (alignment().testFlag(Qt::AlignBottom)) {
            yOffset = std::max<qreal>(0.0, cr.height() - y);
        }
        p.setPen(textCol);
        layout.draw(&p, QPointF(cr.left(), cr.top() + yOffset));
    }

private:
    qreal m_textAlpha = 0.68;
    qreal m_dotAlphaFactor = 0.42;
};

QLabel *makeMutedDotLabel(QString text = {}, double scale = 1.0, qreal textAlpha = 0.68)
{
    auto *widget = new MutedDotLabel(std::move(text), textAlpha, 0.42);
    if (scale != 1.0) {
        auto font = widget->font();
        font.setPointSizeF(font.pointSizeF() * scale);
        widget->setFont(font);
    }
    return widget;
}

QLabel *makeLabel(QString text = {}, bool heading = false, double scale = 1.0)
{
    auto *widget = new QLabel;
    widget->setTextFormat(Qt::PlainText);
    widget->setWordWrap(true);
    widget->setText(std::move(text));
    if (heading || scale != 1.0) {
        auto font = widget->font();
        if (heading) font.setWeight(QFont::DemiBold);
        if (scale != 1.0) font.setPointSizeF(font.pointSizeF() * scale);
        widget->setFont(font);
    }
    return widget;
}

QString fact(const Fact<QString> &value)
{
    if (const auto *text = std::get_if<QString>(&value)) return *text;
    if (std::holds_alternative<PrivacyClass>(value)) return u"Withheld"_s;
    return {};
}

QString itemTitle(const Item &item)
{
    const auto title = fact(item.fields.title);
    const auto name = fact(item.fields.name);
    if (!title.isEmpty()) return title;
    if (!name.isEmpty()) return name;
    return u"Title unavailable"_s;
}

QString credits(const Item &item)
{
    QString text;
    if (const auto *names = std::get_if<QVector<Credit>>(&item.fields.credits)) {
        for (const auto &credit : *names) text += credit.name + credit.join.value_or(QString());
    } else if (std::holds_alternative<PrivacyClass>(item.fields.credits)) {
        text = u"Withheld"_s;
    }
    return text.trimmed();
}

QString formatDuration(const Item &item)
{
    if (const auto *ms = std::get_if<quint64>(&item.fields.durationMs); ms && *ms > 0) {
        const quint64 totalSec = (*ms + 500) / 1000;
        const quint64 mins = totalSec / 60;
        const quint64 secs = totalSec % 60;
        return QStringLiteral("%1:%2").arg(mins).arg(secs, 2, 10, QLatin1Char('0'));
    }
    return {};
}

QString kindLabel(SubjectKind subject)
{
    using enum SubjectKind;
    switch (subject) {
    case Track: return u"Track"_s;
    case Recording: return u"Song"_s;
    case Release: return u"Album"_s;
    case ReleaseGroup: return u"Release"_s;
    case Artist: return u"Artist"_s;
    case Work: return u"Work"_s;
    case Playlist: return u"Playlist"_s;
    case Genre: return u"Genre"_s;
    case Link: return u"Link"_s;
    }
    Q_UNREACHABLE_RETURN(QString());
}

bool isTrackLike(const Item &item)
{
    return item.isTrackLike();
}

bool isPlayableTrack(const Item &item)
{
    return item.isDeliverable();
}

QString mediaUriForItem(const QString &extension, const Item &item)
{
    const QString key = item.listing ? item.listing->source.ref.key : item.source.ref.key;
    return MediaRef{extension, key}.toUri();
}

bool isPlayableCollection(const Item &item)
{
    return item.kind == SubjectKind::Playlist || item.kind == SubjectKind::Release
        || item.kind == SubjectKind::ReleaseGroup;
}

QString extensionAccountSignature(const ExtensionStatus &ext)
{
    QString conn;
    for (const auto &c : ext.connections) {
        if (!c.retired) {
            conn = QStringLiteral("%1#%2").arg(c.ref.id).arg(c.ref.generation);
            break;
        }
    }
    return QStringLiteral("%1|%2|%3|%4")
        .arg(static_cast<int>(ext.state))
        .arg(conn, ext.accountLabel, ext.accountHandle);
}

QString normalizeSectionKey(const QString &heading, int fallbackIdx)
{
    const QString trimmed = heading.trimmed().toLower();
    if (!trimmed.isEmpty()) return trimmed;
    return QStringLiteral("section-%1").arg(fallbackIdx);
}

QString failure(const QString &code)
{
    if (code == u"needs_sign_in"_s || code == u"auth_expired"_s)
        return u"Sign-in required. Open Accounts and activity to connect or sign in."_s;
    if (code == u"stale_connection"_s) return u"Connection changed or disconnected. Open Accounts and activity for its status."_s;
    if (code == u"degraded"_s || code == u"upstream_unavailable"_s || code == u"storage_unavailable"_s)
        return u"The catalogue service is temporarily degraded."_s;
    if (code == u"capability_denied"_s) return u"Catalogue access requires an enabled and approved extension."_s;
    if (code == u"extension_unavailable"_s || code == u"unavailable"_s || code == u"extension_exited"_s)
        return u"The catalogue service is unavailable."_s;
    if (code == u"unknown_item"_s) return u"The selected item is unavailable."_s;
    return u"The catalogue request was refused or could not be completed."_s;
}

QScrollArea *createResultArea(QVBoxLayout *outer, QVBoxLayout *&layout)
{
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget;
    layout = new QVBoxLayout(content);
    layout->setContentsMargins(16, 10, 16, 14);
    layout->setSpacing(10);
    scroll->setWidget(content);
    OverlayScrollBar::install(scroll, Qt::Vertical);
    SmoothScroller::install(scroll, Qt::Vertical);
    outer->addWidget(scroll, 1);
    return scroll;
}

void clearLayout(QLayout *layout)
{
    while (auto *item = layout->takeAt(0)) {
        if (auto *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        if (auto *child = item->layout()) clearLayout(child);
        delete item;
    }
}

void setStatus(QLabel *status, const QString &text)
{
    if (status->text() == text) return;
    status->setText(text);
    if (status->isVisible() && QAccessible::isActive()) {
        QAccessibleAnnouncementEvent changed(status, text);
        QAccessible::updateAccessibility(&changed);
    }
}

void paintPlaceholderCover(QPainter *p, const QRectF &rect, const QPalette &pal, qreal radius)
{
    QColor fill = pal.color(QPalette::WindowText);
    fill.setAlphaF(0.06f);
    QPainterPath path;
    path.addRoundedRect(rect, radius, radius);
    p->fillPath(path, fill);

    QColor noteColor = pal.color(QPalette::WindowText);
    noteColor.setAlphaF(0.26f);
    p->save();
    p->setPen(QPen(noteColor, std::max(1.2, rect.width() / 42.0), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p->setBrush(noteColor);
    const QPointF c = rect.center();
    const qreal u = rect.width() * 0.14;
    p->drawLine(QPointF(c.x() + u * 0.4, c.y() - u * 1.1), QPointF(c.x() + u * 0.4, c.y() + u * 0.85));
    p->drawLine(QPointF(c.x() + u * 0.4, c.y() - u * 1.1), QPointF(c.x() + u * 1.35, c.y() - u * 0.72));
    p->drawEllipse(QPointF(c.x() - u * 0.15, c.y() + u * 0.92), u * 0.58, u * 0.44);
    p->restore();
}

QPixmap roundedPixmap(const QPixmap &src, int side, qreal radius)
{
    if (src.isNull() || side <= 0) return {};
    const qreal dpr = qApp ? qApp->devicePixelRatio() : 1.0;
    const int px = static_cast<int>(std::round(side * dpr));
    QPixmap scaled = src.scaled(px, px, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
    QPixmap out(px, px);
    out.setDevicePixelRatio(dpr);
    out.fill(Qt::transparent);
    QPainter p(&out);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    QPainterPath clip;
    clip.addRoundedRect(QRectF(0, 0, side, side), radius, radius);
    p.setClipPath(clip);
    const int sx = (scaled.width() - px) / 2;
    const int sy = (scaled.height() - px) / 2;
    p.drawPixmap(QRectF(0, 0, side, side), scaled, QRectF(sx, sy, px, px));
    return out;
}

class FoldableSectionHeader final : public QFrame {
public:
    std::function<void()> onToggle;
    std::function<void(const QPoint &)> onContextMenu;

    FoldableSectionHeader(const QString &title, int count, bool folded, QLabel *&chevronOut, QWidget *parent = nullptr)
        : QFrame(parent)
    {
        setObjectName(u"catalogueSectionHeader"_s);
        setCursor(Qt::PointingHandCursor);
        setContextMenuPolicy(Qt::CustomContextMenu);
        auto *row = new QHBoxLayout(this);
        row->setContentsMargins(4, 4, 6, 4);
        row->setSpacing(6);

        auto *chev = makeLabel(folded ? u"▸"_s : u"▾"_s, true, 1.0);
        chev->setWordWrap(false);
        chev->setFixedWidth(14);
        row->addWidget(chev);
        chevronOut = chev;

        auto *titleLbl = makeLabel(title, true, 1.08);
        titleLbl->setWordWrap(false);
        row->addWidget(titleLbl);

        if (count > 0) {
            auto *countLbl = makeLabel(QString::number(count), false, 0.88);
            countLbl->setWordWrap(false);
            countLbl->setProperty("catalogueMutedAlpha", 0.55);
            QColor muted = QApplication::palette(countLbl).color(QPalette::WindowText);
            muted.setAlphaF(0.55f);
            countLbl->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
            row->addWidget(countLbl);
        }
        row->addStretch(1);

        connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
            if (onContextMenu) onContextMenu(mapToGlobal(pos));
        });
    }

protected:
    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && rect().contains(event->pos())) {
            if (onToggle) onToggle();
            event->accept();
            return;
        }
        QFrame::mouseReleaseEvent(event);
    }
};

class CatalogueCardDelegate final : public QStyledItemDelegate {
public:
    int gridCoverSide = kDefaultGridCoverSide;
    int listRowHeight = kDefaultListRowH;

    explicit CatalogueCardDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}

    QRect playButtonRect(const QRect &itemRect, bool grid) const
    {
        if (grid) {
            const int coverX = itemRect.left() + (itemRect.width() - gridCoverSide) / 2;
            const int coverY = itemRect.top() + 8;
            const int d = std::clamp(gridCoverSide / 4, 24, 38);
            const int pad = std::max(5, gridCoverSide / 20);
            return QRect(coverX + gridCoverSide - d - pad, coverY + gridCoverSide - d - pad, d, d);
        }
        const int coverSide = std::clamp(listRowHeight - 6, 14, 48);
        const int coverY = itemRect.top() + (itemRect.height() - coverSide) / 2;
        return QRect(itemRect.left() + 8, coverY, coverSide, coverSide);
    }

    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        if (index.data(RoleGridMode).toBool()) {
            return QSize(gridCardWidth(gridCoverSide), gridCardHeight(gridCoverSide));
        }
        const int w = option.widget ? std::max(320, option.widget->width() - 20) : 480;
        return QSize(w, listRowHeight);
    }

    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override
    {
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing, true);
        painter->setRenderHint(QPainter::SmoothPixmapTransform, true);

        const bool grid = index.data(RoleGridMode).toBool();
        const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
        const bool selected = option.state.testFlag(QStyle::State_Selected);
        const bool active = option.state.testFlag(QStyle::State_Active);
        const bool playable = index.data(RolePlayable).toBool();
        const QPalette pal = option.widget ? QApplication::palette(option.widget) : option.palette;
        const QColor textCol = SelectionColors::tableSelectedText(pal);
        QColor mutedCol = textCol;
        mutedCol.setAlphaF(0.66f);
        const QColor accent = pal.color(QPalette::Highlight);

        QRect cardRect = grid ? option.rect.adjusted(2, 2, -2, -2) : option.rect.adjusted(1, 0, -1, 0);
        if (selected) {
            painter->setBrush(SelectionColors::tableSelectedFill(pal, active));
            painter->setPen(grid ? QPen(accent, 1.0) : Qt::NoPen);
            if (grid) painter->drawRoundedRect(cardRect, 7, 7);
            else painter->fillRect(cardRect, SelectionColors::tableSelectedFill(pal, active));
        } else if (hovered) {
            painter->setBrush(SelectionColors::tableHoverFill(pal));
            painter->setPen(Qt::NoPen);
            if (grid) painter->drawRoundedRect(cardRect, 7, 7);
            else painter->fillRect(cardRect, SelectionColors::tableHoverFill(pal));
        }

        const QString title = index.data(RoleTitle).toString();
        const QString subtitle = index.data(RoleSubtitle).toString();
        const QString duration = index.data(RoleDuration).toString();
        const QIcon icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));

        if (grid) {
            const int coverX = option.rect.left() + (option.rect.width() - gridCoverSide) / 2;
            const int coverY = option.rect.top() + 8;
            const QRectF coverRect(coverX, coverY, gridCoverSide, gridCoverSide);
            const qreal radius = gridCoverSide >= 120 ? 6.0 : 4.0;

            if (!icon.isNull()) {
                const QPixmap pm = roundedPixmap(icon.pixmap(gridCoverSide, gridCoverSide), gridCoverSide, radius);
                if (!pm.isNull()) {
                    painter->drawPixmap(coverRect.toRect(), pm);
                } else {
                    paintPlaceholderCover(painter, coverRect, pal, radius);
                }
            } else {
                paintPlaceholderCover(painter, coverRect, pal, radius);
            }

            QColor border = textCol;
            border.setAlphaF(0.12f);
            painter->setPen(QPen(border, 1.0));
            painter->setBrush(Qt::NoBrush);
            painter->drawRoundedRect(coverRect.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);

            if (playable && (hovered || selected)) {
                const QRect playRect = playButtonRect(option.rect, true);
                painter->setPen(Qt::NoPen);
                painter->setBrush(QColor(0, 0, 0, 75));
                painter->drawEllipse(playRect.translated(0, 2));
                painter->setBrush(accent);
                painter->drawEllipse(playRect);

                QPainterPath tri;
                const QPointF c = playRect.center();
                const qreal s = playRect.width() * 0.16;
                tri.moveTo(c.x() - s * 0.7, c.y() - s * 1.05);
                tri.lineTo(c.x() + s * 1.2, c.y());
                tri.lineTo(c.x() - s * 0.7, c.y() + s * 1.05);
                tri.closeSubpath();
                painter->setBrush(pal.color(QPalette::HighlightedText));
                painter->drawPath(tri);
            }

            QFont titleFont = option.font;
            titleFont.setWeight(QFont::DemiBold);
            if (gridCoverSide < 108) titleFont.setPointSizeF(std::max(8.0, titleFont.pointSizeF() * 0.90));
            painter->setFont(titleFont);
            painter->setPen(textCol);
            const QFontMetrics titleFm(titleFont);
            const QRect titleRect(coverX, coverY + gridCoverSide + 6, gridCoverSide, titleFm.height() + 2);
            painter->drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter,
                              titleFm.elidedText(title, Qt::ElideRight, titleRect.width()));

            if (!subtitle.isEmpty()) {
                QFont subFont = option.font;
                subFont.setPointSizeF(std::max(7.5, subFont.pointSizeF() * (gridCoverSide < 108 ? 0.82 : 0.90)));
                painter->setFont(subFont);
                QColor dotCol = mutedCol;
                dotCol.setAlphaF(mutedCol.alphaF() * 0.42f);
                const QFontMetrics subFm(subFont);
                const QRect subRect(coverX, titleRect.bottom() + 1, gridCoverSide, subFm.height() + 2);
                drawTextWithMutedDots(painter, subRect, subFm, subtitle, mutedCol, dotCol);
            }
        } else {
            const int coverSide = std::clamp(option.rect.height() - 6, 14, 48);
            const int coverX = option.rect.left() + 8;
            const int coverY = option.rect.top() + (option.rect.height() - coverSide) / 2;
            const QRectF coverRect(coverX, coverY, coverSide, coverSide);
            const qreal radius = coverSide >= 28 ? 4.0 : 2.5;

            if (!icon.isNull()) {
                const QPixmap pm = icon.pixmap(coverSide, coverSide);
                if (!pm.isNull()) {
                    QPainterPath clip;
                    clip.addRoundedRect(coverRect, radius, radius);
                    painter->save();
                    painter->setClipPath(clip);
                    painter->drawPixmap(coverRect.toRect(), pm);
                    painter->restore();
                } else {
                    paintPlaceholderCover(painter, coverRect, pal, radius);
                }
            } else {
                paintPlaceholderCover(painter, coverRect, pal, radius);
            }

            if (playable && hovered && coverSide >= 20) {
                painter->setPen(Qt::NoPen);
                painter->setBrush(QColor(0, 0, 0, 145));
                painter->drawRoundedRect(coverRect, radius, radius);
                QPainterPath tri;
                const QPointF c = coverRect.center();
                const qreal s = std::max(2.5, coverSide * 0.16);
                tri.moveTo(c.x() - s * 0.65, c.y() - s);
                tri.lineTo(c.x() + s * 1.1, c.y());
                tri.lineTo(c.x() - s * 0.65, c.y() + s);
                tri.closeSubpath();
                painter->setBrush(Qt::white);
                painter->drawPath(tri);
            }

            const int durWidth = duration.isEmpty() ? 0 : 54;
            const int textLeft = coverX + coverSide + 10;
            const int textWidth = std::max(60, option.rect.right() - textLeft - durWidth - 10);
            const bool compactSingleLine = option.rect.height() < 34;

            QFont titleFont = option.font;
            titleFont.setWeight(QFont::DemiBold);
            painter->setFont(titleFont);
            painter->setPen(textCol);
            const QFontMetrics titleFm(titleFont);

            if (compactSingleLine) {
                QColor dotCol = mutedCol;
                dotCol.setAlphaF(mutedCol.alphaF() * 0.42f);
                const QString combined = subtitle.isEmpty() ? title : title + u"  ·  "_s + subtitle;
                const int secStart = subtitle.isEmpty() ? -1 : static_cast<int>(title.size()) + 5;
                drawTextWithMutedDots(painter, QRect(textLeft, option.rect.top(), textWidth, option.rect.height()),
                                      titleFm, combined, textCol, dotCol, secStart, mutedCol);
            } else {
                const int titleY = subtitle.isEmpty()
                    ? option.rect.top() + (option.rect.height() - titleFm.height()) / 2
                    : option.rect.top() + std::max(3, (option.rect.height() - titleFm.height() * 2) / 2);
                painter->drawText(QRect(textLeft, titleY, textWidth, titleFm.height()),
                                  Qt::AlignLeft | Qt::AlignVCenter,
                                  titleFm.elidedText(title, Qt::ElideRight, textWidth));

                if (!subtitle.isEmpty()) {
                    QFont subFont = option.font;
                    subFont.setPointSizeF(std::max(8.0, subFont.pointSizeF() * 0.90));
                    painter->setFont(subFont);
                    QColor dotCol = mutedCol;
                    dotCol.setAlphaF(mutedCol.alphaF() * 0.42f);
                    const QFontMetrics subFm(subFont);
                    drawTextWithMutedDots(painter, QRect(textLeft, titleY + titleFm.height() + 1, textWidth, subFm.height()),
                                          subFm, subtitle, mutedCol, dotCol);
                }
            }

            if (!duration.isEmpty()) {
                painter->setFont(option.font);
                painter->setPen(mutedCol);
                painter->drawText(QRect(option.rect.right() - durWidth - 10, option.rect.top(),
                                        durWidth, option.rect.height()),
                                  Qt::AlignRight | Qt::AlignVCenter, duration);
            }
        }
        painter->restore();
    }
};

class CatalogueListWidget final : public QListWidget {
public:
    std::function<void(int row)> onQuickPlay;
    std::function<void(int row, const QPoint &globalPos)> onContextMenu;
    std::function<void(int delta)> onZoomDelta;
    std::function<void()> onInteraction;
    CatalogueCardDelegate *cardDelegate = nullptr;
    bool isGridMode = false;
    bool isHorizontalCarousel = false;

    explicit CatalogueListWidget(QWidget *parent = nullptr) : QListWidget(parent)
    {
        setMouseTracking(true);
        setContextMenuPolicy(Qt::CustomContextMenu);
        connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
            if (onInteraction) onInteraction();
            if (auto *it = itemAt(pos); it && onContextMenu) {
                onContextMenu(it->data(RoleRowIndex).toInt(), viewport()->mapToGlobal(pos));
            }
        });
    }

    void applyZoom(int gridCoverSide, int listRowHeight)
    {
        if (!cardDelegate) return;
        cardDelegate->gridCoverSide = gridCoverSide;
        cardDelegate->listRowHeight = listRowHeight;
        if (isGridMode) {
            const int cw = gridCardWidth(gridCoverSide);
            const int ch = gridCardHeight(gridCoverSide);
            setGridSize(QSize(cw + 8, ch + 8));
            setIconSize(QSize(gridCoverSide, gridCoverSide));
            if (isHorizontalCarousel) {
                setFixedHeight(ch + 14);
            } else {
                setMinimumHeight(ch + 14);
                setMaximumHeight(QWIDGETSIZE_MAX);
            }
        } else {
            const int thumb = std::clamp(listRowHeight - 6, 14, 48);
            setIconSize(QSize(thumb, thumb));
        }
        doItemsLayout();
        viewport()->update();
    }

protected:
    void wheelEvent(QWheelEvent *event) override
    {
        if (event->modifiers().testFlag(Qt::ControlModifier)) {
            int delta = event->angleDelta().y();
            if (delta == 0) delta = event->pixelDelta().y();
            if (delta != 0 && onZoomDelta) {
                onZoomDelta(delta > 0 ? 1 : -1);
            }
            event->accept();
            return;
        }
        if (onInteraction) onInteraction();
        if (isHorizontalCarousel && !event->modifiers().testFlag(Qt::ShiftModifier)) {
            const QPoint pd = event->pixelDelta();
            const QPoint ad = event->angleDelta();
            const int dx = pd.x() != 0 ? pd.x() : ad.x();
            const int dy = pd.y() != 0 ? pd.y() : ad.y();
            if (std::abs(dy) >= std::abs(dx) && dy != 0) {
                // Propagate plain vertical wheel events directly to the parent scroll view.
                event->ignore();
                return;
            }
        }
        QListWidget::wheelEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (onInteraction) onInteraction();
        if (event->button() == Qt::LeftButton && cardDelegate) {
            if (auto *it = itemAt(event->pos())) {
                if (it->data(RolePlayable).toBool()) {
                    const QRect itemRect = visualItemRect(it);
                    const QRect hitRect = cardDelegate->playButtonRect(itemRect, isGridMode).adjusted(-4, -4, 4, 4);
                    if (hitRect.contains(event->pos())) {
                        if (onQuickPlay) onQuickPlay(it->data(RoleRowIndex).toInt());
                        event->accept();
                        return;
                    }
                }
            }
        }
        QListWidget::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (cardDelegate) {
            if (auto *it = itemAt(event->pos())) {
                const bool overPlay = it->data(RolePlayable).toBool()
                    && cardDelegate->playButtonRect(visualItemRect(it), isGridMode)
                           .adjusted(-4, -4, 4, 4)
                           .contains(event->pos());
                viewport()->setCursor(overPlay ? Qt::PointingHandCursor : Qt::ArrowCursor);
            } else {
                viewport()->setCursor(Qt::ArrowCursor);
            }
        }
        QListWidget::mouseMoveEvent(event);
    }
};

class DetailHeroClip final : public QWidget {
public:
    explicit DetailHeroClip(QWidget *inner, QWidget *parent = nullptr)
        : QWidget(parent), m_inner(inner)
    {
        setObjectName(u"catalogueDetailHeroClip"_s);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        if (m_inner) {
            m_inner->setParent(this);
            m_inner->show();
        }
        syncLayout();
    }

    int fullHeight() const { return m_fullHeight; }
    int scrollOffset() const { return m_offset; }

    void setScrollOffset(int offset)
    {
        syncFullHeight();
        const int clamped = std::clamp(offset, 0, m_fullHeight);
        if (clamped == m_offset && height() == std::max(0, m_fullHeight - clamped)) return;
        m_offset = clamped;
        setFixedHeight(std::max(0, m_fullHeight - m_offset));
        if (m_inner) {
            const int w = width() > 0 ? width() : m_inner->sizeHint().width();
            m_inner->setGeometry(0, -m_offset, w, m_fullHeight);
        }
        update();
    }

    void syncLayout()
    {
        syncFullHeight();
        m_offset = std::clamp(m_offset, 0, m_fullHeight);
        setFixedHeight(std::max(0, m_fullHeight - m_offset));
        if (m_inner) {
            const int w = width() > 0 ? width() : m_inner->sizeHint().width();
            m_inner->setGeometry(0, -m_offset, w, m_fullHeight);
        }
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        if (m_inner && width() > 0) {
            m_inner->setFixedWidth(width());
            syncFullHeight();
            m_offset = std::clamp(m_offset, 0, m_fullHeight);
            setFixedHeight(std::max(0, m_fullHeight - m_offset));
            m_inner->setGeometry(0, -m_offset, width(), m_fullHeight);
        }
    }

private:
    void syncFullHeight()
    {
        if (!m_inner) {
            m_fullHeight = 0;
            return;
        }
        if (auto *lay = m_inner->layout()) lay->activate();
        const int h = (m_inner->hasHeightForWidth() && width() > 0)
            ? m_inner->heightForWidth(width())
            : m_inner->sizeHint().height();
        m_fullHeight = std::max(h, m_inner->minimumSizeHint().height());
    }

    QPointer<QWidget> m_inner;
    int m_fullHeight = 0;
    int m_offset = 0;
};

QString subjectKindName(SubjectKind kind)
{
    switch (kind) {
    case SubjectKind::Track: return u"track"_s;
    case SubjectKind::Recording: return u"recording"_s;
    case SubjectKind::Release: return u"release"_s;
    case SubjectKind::ReleaseGroup: return u"release_group"_s;
    case SubjectKind::Artist: return u"artist"_s;
    case SubjectKind::Work: return u"work"_s;
    case SubjectKind::Playlist: return u"playlist"_s;
    case SubjectKind::Genre: return u"genre"_s;
    case SubjectKind::Link: return u"link"_s;
    }
    return u"playlist"_s;
}

QString serviceNameForItem(const Item &item, const QString &fallbackExt,
                           const ServiceRoutingTable *routing, SubjectKind targetKind)
{
    if (routing) {
        if (const auto declared = routing->serviceItem(fallbackExt, subjectKindName(targetKind)))
            return declared->service;
        if (const QString primary = routing->primaryService(fallbackExt); !primary.isEmpty())
            return primary;
    }
    if (!item.source.ref.service.isEmpty()) return item.source.ref.service;
    if (fallbackExt == u"org.muzaiten.ytm"_s) return u"ytm"_s;
    return fallbackExt;
}

const auto fallbackMessage = u"This layout is unavailable. Showing standard catalogue details."_s;
} // namespace

ExtensionCatalogueView::ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent)
    : QWidget(parent), m_client(client), m_cache(cache)
{
    setObjectName(u"extensionCatalogue"_s);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    // Unified Hub Header Bar
    m_headerBar = new QFrame(this);
    m_headerBar->setObjectName(u"catalogueHeaderBar"_s);
    auto *headerLayout = new QHBoxLayout(m_headerBar);
    headerLayout->setContentsMargins(12, 6, 12, 6);
    headerLayout->setSpacing(8);

    m_back = new QPushButton(u"&Back"_s, m_headerBar);
    m_back->setObjectName(u"catalogueBack"_s);
    m_back->setFlat(true);
    m_back->setCursor(Qt::PointingHandCursor);
    headerLayout->addWidget(m_back);

    m_title = makeLabel({}, true, 1.12);
    m_title->setWordWrap(false);
    headerLayout->addWidget(m_title);

    m_destTabContainer = new QWidget(m_headerBar);
    m_destTabContainer->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_destTabContainer, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        if (m_destinations.size() <= 1) return;
        QMenu menu(this);
        menu.addAction(u"Customize extension tabs…"_s, this, &ExtensionCatalogueView::openCustomizeDestTabsDialog);
        menu.exec(m_destTabContainer->mapToGlobal(pos));
    });
    m_destTabLayout = new QHBoxLayout(m_destTabContainer);
    m_destTabLayout->setContentsMargins(6, 0, 0, 0);
    m_destTabLayout->setSpacing(2);
    headerLayout->addWidget(m_destTabContainer);

    headerLayout->addStretch(1);

    m_browse = new QPushButton(u"B&rowse"_s, m_headerBar);
    m_browse->setFlat(true);
    m_browse->setCursor(Qt::PointingHandCursor);
    m_browse->hide();
    headerLayout->addWidget(m_browse);

    m_search = new QLineEdit(m_headerBar);
    m_search->setObjectName(u"catalogueSearch"_s);
    m_search->setAccessibleName(u"Catalogue search"_s);
    m_search->setPlaceholderText(u"Search catalogue…"_s);
    m_search->setClearButtonEnabled(true);
    m_search->setMaxLength(1024);
    m_search->setMinimumWidth(190);
    m_search->setMaximumWidth(280);
    headerLayout->addWidget(m_search);

    m_find = new QPushButton(u"&Search"_s, m_headerBar);
    m_find->setCursor(Qt::PointingHandCursor);
    headerLayout->addWidget(m_find);

    m_accountSwitcher = new QToolButton(m_headerBar);
    m_accountSwitcher->setObjectName(u"catalogueAccountSwitcher"_s);
    m_accountSwitcher->setPopupMode(QToolButton::InstantPopup);
    m_accountSwitcher->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_accountSwitcher->setAutoRaise(true);
    m_accountSwitcher->setCursor(Qt::PointingHandCursor);
    m_accountSwitcher->hide();
    headerLayout->addWidget(m_accountSwitcher);

    m_accounts = new QPushButton(u"&Accounts and activity…"_s, m_headerBar);
    m_accounts->setObjectName(u"catalogueAccounts"_s);
    m_accounts->setFlat(true);
    m_accounts->setCursor(Qt::PointingHandCursor);
    headerLayout->addWidget(m_accounts);

    m_overflowBtn = new QToolButton(m_headerBar);
    m_overflowBtn->setObjectName(u"catalogueOverflow"_s);
    m_overflowBtn->setText(u"⋯"_s);
    m_overflowBtn->setToolTip(u"More options"_s);
    m_overflowBtn->setPopupMode(QToolButton::InstantPopup);
    m_overflowBtn->setAutoRaise(true);
    m_overflowBtn->setCursor(Qt::PointingHandCursor);
    m_overflowBtn->setStyleSheet(QStringLiteral(
        "QToolButton::menu-indicator { image: none; width: 0px; }"));
    headerLayout->addWidget(m_overflowBtn);

    outer->addWidget(m_headerBar);

    m_stack = new QStackedWidget(this);
    outer->addWidget(m_stack, 1);

    // Page 0: Browse / Search Results
    m_page = new QWidget(m_stack);
    auto *pageLayout = new QVBoxLayout(m_page);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    pageLayout->setSpacing(0);

    auto *pageStatusRow = new QHBoxLayout;
    pageStatusRow->setContentsMargins(16, 6, 16, 0);
    m_pageStatus = makeLabel({}, false, 0.92);
    m_pageStatus->setObjectName(u"cataloguePageStatus"_s);
    pageStatusRow->addWidget(m_pageStatus, 1);
    m_nextButton = new QPushButton(u"&Next page"_s, m_page);
    m_nextButton->setObjectName(u"catalogueNext"_s);
    m_nextButton->setCursor(Qt::PointingHandCursor);
    pageStatusRow->addWidget(m_nextButton);
    pageLayout->addLayout(pageStatusRow);

    m_pageScroll = createResultArea(pageLayout, m_results);
    m_stack->addWidget(m_page);

    // Page 1: Detail View
    m_detail = new QWidget(m_stack);
    auto *detailLayout = new QVBoxLayout(m_detail);
    detailLayout->setContentsMargins(0, 0, 0, 0);
    detailLayout->setSpacing(0);
    auto *detailStatusRow = new QHBoxLayout;
    detailStatusRow->setContentsMargins(16, 6, 16, 0);
    m_detailStatus = makeLabel({}, false, 0.92);
    m_detailStatus->setObjectName(u"catalogueDetailStatus"_s);
    detailStatusRow->addWidget(m_detailStatus, 1);
    detailLayout->addLayout(detailStatusRow);

    m_detailScroll = createResultArea(detailLayout, m_detailResults);
    m_stack->addWidget(m_detail);

    m_coverTimer = new QTimer(this);
    m_coverTimer->setSingleShot(true);
    connect(m_coverTimer, &QTimer::timeout, this, [this] {
        m_coverTimerImmediate = false;
        loadCovers();
    });

    for (auto *scroll : {m_pageScroll, m_detailScroll}) {
        watchCovers(scroll->viewport());
        connect(scroll->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
            touchInteraction();
            queueCovers(true);
        });
    }
    connect(m_detailScroll->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        if (!shouldAutoPaginateDetail() || m_detailLoadingMore || m_stack->currentWidget() != m_detail) return;
        const auto *bar = m_detailScroll->verticalScrollBar();
        if (bar->maximum() > 0 && value > 0 && value >= bar->maximum() - 220) {
            loadMoreDetailTracks();
        }
    });

    connect(m_back, &QPushButton::clicked, this, &ExtensionCatalogueView::back);
    new QShortcut(QKeySequence(Qt::Key_Escape), this, this, &ExtensionCatalogueView::back, Qt::WidgetWithChildrenShortcut);
    new QShortcut(QKeySequence(Qt::AltModifier | Qt::Key_Left), this, this, &ExtensionCatalogueView::back, Qt::WidgetWithChildrenShortcut);
    connect(m_accounts, &QPushButton::clicked, this, [this] { emit accountsRequested(m_extension, m_account); });
    connect(m_browse, &QPushButton::clicked, this, [this] {
        touchInteraction();
        m_search->clear();
        if (!m_ready) reopen(true);
        else requestPage(Browse{m_destination, {}});
    });
    const auto doSearch = [this] {
        touchInteraction();
        const auto query = m_search->text().trimmed();
        if (m_ready && !query.isEmpty()) requestPage(ExtensionCatalogue::Search{query, {}});
    };
    connect(m_search, &QLineEdit::returnPressed, this, doSearch);
    connect(m_find, &QPushButton::clicked, this, doSearch);
    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &text) {
        if (text.isEmpty() && std::holds_alternative<ExtensionCatalogue::Search>(m_pageQuery) && m_ready) {
            requestPage(Browse{m_destination, {}});
        }
        controls();
    });
    connect(m_nextButton, &QPushButton::clicked, this, [this] {
        touchInteraction();
        if (m_next.isNull()) return;
        auto query = m_pageQuery;
        const bool likedAppend = m_destination == u"liked"_s && std::holds_alternative<Browse>(query);
        if (auto *browse = std::get_if<Browse>(&query)) browse->cursor = m_next;
        if (auto *searchPage = std::get_if<ExtensionCatalogue::Search>(&query)) searchPage->cursor = m_next;
        requestPage(std::move(query), likedAppend);
    });
    connect(client, &CoreClient::catalogueUpdated, this, &ExtensionCatalogueView::accept);
    connect(client, &CoreClient::catalogueArtworkUpdated, this, &ExtensionCatalogueView::acceptCover);
    if (cache) connect(cache, &ArtworkCache::extensionRenditionReady, this, &ExtensionCatalogueView::sendCover);

    applyTheme();
}

ExtensionCatalogueView::~ExtensionCatalogueView() { leave(); }

void ExtensionCatalogueView::setSettingsAccessors(std::function<QString(const QString &)> getter,
                                                  std::function<void(const QString &, const QString &)> setter)
{
    m_getSetting = std::move(getter);
    m_setSetting = std::move(setter);
    m_prefsLoaded = false;
    loadPreferences();
}

void ExtensionCatalogueView::setRatingLookup(std::function<QHash<QString, std::pair<int, QString>>(const QVector<Track> &tracks)> lookup)
{
    m_ratingLookup = std::move(lookup);
}

void ExtensionCatalogueView::updateTrackRating(const QString &mediaPath, const QString &recordingSubject,
                                               int rating0To100, bool hasUserRating, const QString &ownerKey)
{
    for (const auto &tbl : m_pageTrackTables) {
        if (tbl) tbl->updateTrackRating(mediaPath, recordingSubject, rating0To100, hasUserRating, ownerKey);
    }
    if (m_detailTable) {
        m_detailTable->updateTrackRating(mediaPath, recordingSubject, rating0To100, hasUserRating, ownerKey);
    }
    for (const auto &tbl : m_detailTrackTables) {
        if (tbl) tbl->updateTrackRating(mediaPath, recordingSubject, rating0To100, hasUserRating, ownerKey);
    }
}

QHash<QString, std::pair<int, QString>> ExtensionCatalogueView::lookupRatingsForItems(
    const QVector<Item> &items, const QVector<int> &rows) const
{
    if (!m_ratingLookup || items.isEmpty()) return {};
    QVector<Track> tracks;
    if (rows.isEmpty()) {
        tracks.reserve(items.size());
        for (const auto &it : items) {
            Track t = trackFromCatalogueItem(it);
            if (!t.path.isEmpty()) tracks.append(std::move(t));
        }
    } else {
        tracks.reserve(rows.size());
        for (const int r : rows) {
            if (r >= 0 && r < items.size()) {
                Track t = trackFromCatalogueItem(items.at(r));
                if (!t.path.isEmpty()) tracks.append(std::move(t));
            }
        }
    }
    if (tracks.isEmpty()) return {};
    return m_ratingLookup(tracks);
}

CatalogueTrackRow ExtensionCatalogueView::buildTrackRow(
    int sourceIndex, const Item &item, bool useTrackNumber,
    const QHash<QString, std::pair<int, QString>> &ratings) const
{
    CatalogueTrackRow row;
    row.sourceIndex = sourceIndex;
    row.displayPosition = (useTrackNumber && item.trackNumber && *item.trackNumber > 0)
        ? *item.trackNumber
        : (sourceIndex + 1);
    row.title = itemTitle(item);
    row.artist = credits(item);
    row.album = item.release ? item.release->title : QString();
    row.date = trackdisplay::isoDate(fact(item.fields.released));
    row.duration = formatDuration(item);
    if (const auto *dur = std::get_if<quint64>(&item.fields.durationMs)) {
        row.durationMs = static_cast<qint64>(*dur);
    }
    row.mediaKey = mediaUriForItem(m_extension, item);
    row.playable = isPlayableTrack(item);
    const auto routing = m_client ? m_client->serviceRouting() : nullptr;
    const QString ratingKey = trackFlagCacheKey(trackFromCatalogueItem(item), routing.get());
    row.ownerKey = ratingKey;
    if (const auto it = ratings.constFind(ratingKey); it != ratings.cend()) {
        row.rating0To100 = it.value().first;
        row.hasUserRating = row.rating0To100 >= 0;
        row.recordingSubject = it.value().second;
    }
    return row;
}

Track ExtensionCatalogueView::trackFromCatalogueItem(const Item &item) const
{
    const auto routing = m_client ? m_client->serviceRouting() : nullptr;
    if (auto projected = projectTrackFromItem(m_extension, m_session.connection.id, routing.get(), item, false))
        return std::move(*projected);
    return {};
}

void ExtensionCatalogueView::updateLikedFooter()
{
    if (!m_likedCountLabel || !m_likedLoadMoreBtn) return;
    const int shown = static_cast<int>(m_items.size());
    const bool hasMore = !m_next.isNull();
    if (m_lastPage.totalCount && *m_lastPage.totalCount > 0) {
        const int total = *m_lastPage.totalCount;
        if (hasMore && shown < total) {
            m_likedCountLabel->setText(u"Showing %1 of %2 tracks"_s.arg(shown).arg(total));
        } else {
            const int displayTotal = hasMore ? total : shown;
            m_likedCountLabel->setText(displayTotal == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(displayTotal));
        }
    } else if (hasMore) {
        m_likedCountLabel->setText(u"Showing %1+ tracks"_s.arg(shown));
    } else {
        m_likedCountLabel->setText(shown == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(shown));
    }
    m_likedLoadMoreBtn->setVisible(hasMore || m_pageAppending);
    m_likedLoadMoreBtn->setEnabled(hasMore && !m_pageAppending);
    m_likedLoadMoreBtn->setText(m_pageAppending ? u"Loading more…"_s : u"Load more tracks"_s);
}

void ExtensionCatalogueView::setPlayingTrackPath(const QString &mediaPath)
{
    if (m_playingMediaKey == mediaPath) return;
    m_playingMediaKey = mediaPath;
    for (const auto &tbl : m_pageTrackTables) {
        if (tbl) tbl->setPlayingMediaKey(m_playingMediaKey);
    }
    if (m_detailTable) m_detailTable->setPlayingMediaKey(m_playingMediaKey);
    for (const auto &tbl : m_detailTrackTables) {
        if (tbl) tbl->setPlayingMediaKey(m_playingMediaKey);
    }
}

void ExtensionCatalogueView::touchInteraction()
{
    m_activeLastInteractionMs = QDateTime::currentMSecsSinceEpoch();
}

void ExtensionCatalogueView::loadPreferences()
{
    if (m_prefsLoaded || !m_getSetting) return;
    m_prefsLoaded = true;

    m_tableSettingsJson = m_getSetting(QString(kSettingTableSettings));

    bool ok = false;
    const int savedGrid = m_getSetting(QString(kSettingGridCoverSide)).toInt(&ok);
    if (ok) m_gridCoverSide = std::clamp(savedGrid, kMinGridCoverSide, kMaxGridCoverSide);

    const int savedList = m_getSetting(QString(kSettingListRowHeight)).toInt(&ok);
    if (ok) m_listRowHeight = std::clamp(savedList, kMinListRowH, kMaxListRowH);

    const auto parseStringSetMap = [](const QString &raw) {
        QHash<QString, QSet<QString>> out;
        const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8());
        if (!doc.isObject()) return out;
        const QJsonObject obj = doc.object();
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            if (!it.value().isArray()) continue;
            QSet<QString> set;
            for (const auto &v : it.value().toArray()) {
                if (const QString s = v.toString(); !s.isEmpty()) set.insert(s);
            }
            if (!set.isEmpty()) out.insert(it.key(), std::move(set));
        }
        return out;
    };
    m_foldedSectionsByPage = parseStringSetMap(m_getSetting(QString(kSettingFoldedSections)));
    m_hiddenSectionsByPage = parseStringSetMap(m_getSetting(QString(kSettingHiddenSections)));

    m_destTabConfigs.clear();
    const QJsonDocument tabsDoc = QJsonDocument::fromJson(m_getSetting(QString(kSettingDestTabs)).toUtf8());
    if (tabsDoc.isObject()) {
        const QJsonObject root = tabsDoc.object();
        for (auto it = root.begin(); it != root.end(); ++it) {
            if (!it.value().isObject()) continue;
            const QJsonObject cfgObj = it.value().toObject();
            DestTabConfig cfg;
            for (const auto &v : cfgObj.value(u"order"_s).toArray()) {
                if (const QString s = v.toString(); !s.isEmpty()) cfg.order.append(s);
            }
            for (const auto &v : cfgObj.value(u"hidden"_s).toArray()) {
                if (const QString s = v.toString(); !s.isEmpty()) cfg.hidden.insert(s);
            }
            m_destTabConfigs.insert(it.key(), std::move(cfg));
        }
    }
}

void ExtensionCatalogueView::saveTableSettings(const QString &json)
{
    m_tableSettingsJson = json;
    if (m_setSetting) m_setSetting(QString(kSettingTableSettings), m_tableSettingsJson);
}

void ExtensionCatalogueView::saveZoomSettings()
{
    if (!m_setSetting) return;
    m_setSetting(QString(kSettingGridCoverSide), QString::number(m_gridCoverSide));
    m_setSetting(QString(kSettingListRowHeight), QString::number(m_listRowHeight));
}

void ExtensionCatalogueView::saveFoldedSections()
{
    if (!m_setSetting) return;
    QJsonObject obj;
    for (auto it = m_foldedSectionsByPage.cbegin(); it != m_foldedSectionsByPage.cend(); ++it) {
        if (it.value().isEmpty()) continue;
        QJsonArray arr;
        for (const auto &k : it.value()) arr.append(k);
        obj.insert(it.key(), arr);
    }
    m_setSetting(QString(kSettingFoldedSections), QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
}

void ExtensionCatalogueView::saveHiddenSections()
{
    if (!m_setSetting) return;
    QJsonObject obj;
    for (auto it = m_hiddenSectionsByPage.cbegin(); it != m_hiddenSectionsByPage.cend(); ++it) {
        if (it.value().isEmpty()) continue;
        QJsonArray arr;
        for (const auto &k : it.value()) arr.append(k);
        obj.insert(it.key(), arr);
    }
    m_setSetting(QString(kSettingHiddenSections), QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact)));
}

void ExtensionCatalogueView::saveDestTabConfigs()
{
    if (!m_setSetting) return;
    QJsonObject root;
    for (auto it = m_destTabConfigs.cbegin(); it != m_destTabConfigs.cend(); ++it) {
        QJsonObject entry;
        QJsonArray orderArr;
        for (const auto &id : it.value().order) orderArr.append(id);
        QJsonArray hiddenArr;
        for (const auto &id : it.value().hidden) hiddenArr.append(id);
        entry.insert(u"order"_s, orderArr);
        entry.insert(u"hidden"_s, hiddenArr);
        root.insert(it.key(), entry);
    }
    m_setSetting(QString(kSettingDestTabs), QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

QString ExtensionCatalogueView::pagePrefsKey() const
{
    return m_extension + QLatin1Char('|') + m_destination;
}

QString ExtensionCatalogueView::tabCacheKey(const QString &extensionId, const QString &destinationId) const
{
    return extensionId + QLatin1Char('|') + m_accountSignature + QLatin1Char('|') + destinationId;
}

void ExtensionCatalogueView::pruneExpiredCachedTabs()
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    for (qsizetype i = m_tabCache.size() - 1; i >= 0; --i) {
        if (nowMs - m_tabCache.at(i).lastInteractionMs > kTabCacheIdleTtlMs) {
            if (m_client && !m_tabCache.at(i).route.isNull()) {
                m_client->closeCatalogue(m_tabCache.at(i).route);
            }
            m_tabCache.removeAt(i);
        }
    }
}

void ExtensionCatalogueView::evictCachedTabsForExtension(const QString &extensionId)
{
    for (qsizetype i = m_tabCache.size() - 1; i >= 0; --i) {
        if (m_tabCache.at(i).extensionId == extensionId) {
            if (m_client && !m_tabCache.at(i).route.isNull()) {
                m_client->closeCatalogue(m_tabCache.at(i).route);
            }
            m_tabCache.removeAt(i);
        }
    }
}

void ExtensionCatalogueView::evictCachedTabByKey(const QString &key)
{
    for (qsizetype i = m_tabCache.size() - 1; i >= 0; --i) {
        if (m_tabCache.at(i).key == key) {
            if (m_client && !m_tabCache.at(i).route.isNull()) {
                m_client->closeCatalogue(m_tabCache.at(i).route);
            }
            m_tabCache.removeAt(i);
        }
    }
}

void ExtensionCatalogueView::clearAllCachedTabs()
{
    for (const auto &entry : m_tabCache) {
        if (m_client && !entry.route.isNull()) {
            m_client->closeCatalogue(entry.route);
        }
    }
    m_tabCache.clear();
}

bool ExtensionCatalogueView::saveCurrentTabToCache()
{
    if (m_route.isNull() || !m_ready || m_opening || m_pageLoading || m_pageAppending || !m_hasRenderedPage) return false;
    if (!std::holds_alternative<Browse>(m_pageQuery)) return false;
    if (m_lastPage.items.isEmpty()) return false;

    pruneExpiredCachedTabs();
    const QString key = tabCacheKey(m_extension, m_destination);
    // Remove any older entry for the same key (closing its superseded route if distinct).
    for (qsizetype i = m_tabCache.size() - 1; i >= 0; --i) {
        if (m_tabCache.at(i).key == key) {
            if (m_client && !m_tabCache.at(i).route.isNull() && m_tabCache.at(i).route != m_route) {
                m_client->closeCatalogue(m_tabCache.at(i).route);
            }
            m_tabCache.removeAt(i);
        }
    }
    CachedTab entry;
    entry.key = key;
    entry.extensionId = m_extension;
    entry.route = m_route;
    entry.serial = m_pageCovers.serial;
    entry.session = m_session;
    entry.pageQuery = m_pageQuery;
    entry.page = m_lastPage;
    entry.presentation = m_lastPresentation;
    entry.resolvedCovers = m_pageResolvedCovers;
    entry.scrollY = m_pageScroll ? m_pageScroll->verticalScrollBar()->value() : 0;
    entry.lastInteractionMs = m_activeLastInteractionMs > 0
        ? m_activeLastInteractionMs
        : QDateTime::currentMSecsSinceEpoch();
    m_tabCache.append(std::move(entry));

    while (m_tabCache.size() > kMaxCachedTabs) {
        const auto oldest = m_tabCache.takeFirst();
        if (m_client && !oldest.route.isNull()) m_client->closeCatalogue(oldest.route);
    }
    return true;
}

void ExtensionCatalogueView::closeActiveRoute()
{
    if (!m_route.isNull() && m_client) m_client->closeCatalogue(m_route);
    m_route = {};
    m_session = {};
    m_ready = false;
    m_opening = false;
    m_pageLoading = false;
    m_pageAppending = false;
    m_detailLoading = false;
    clearPage();
    clearDetail();
    m_stack->setCurrentWidget(m_page);
}

void ExtensionCatalogueView::refreshTheme()
{
    applyTheme();
}

void ExtensionCatalogueView::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!m_refreshingTheme
        && (event->type() == QEvent::PaletteChange
            || event->type() == QEvent::StyleChange
            || event->type() == QEvent::ApplicationPaletteChange
            || event->type() == QEvent::ThemeChange)) {
        applyTheme();
        QTimer::singleShot(0, this, [this]() {
            applyTheme();
        });
    }
}

void ExtensionCatalogueView::applyTheme()
{
    if (m_refreshingTheme) return;
    m_refreshingTheme = true;

    const QPalette pal = QApplication::palette(this);
    const QColor sep = panelSeparatorColor(this);
    m_separatorColor = sep;
    const QColor text = pal.color(QPalette::WindowText);
    QColor muted = text;
    muted.setAlphaF(0.68f);
    const QColor accent = pal.color(QPalette::Highlight);
    const QColor highlightedText = pal.color(QPalette::HighlightedText);
    QColor hoverBg = text;
    hoverBg.setAlphaF(0.07f);
    QColor outlineHoverBg = text;
    outlineHoverBg.setAlphaF(0.08f);
    QColor activeBg = accent;
    activeBg.setAlphaF(0.15f);

    m_headerBar->setStyleSheet(QStringLiteral(
        "QFrame#catalogueHeaderBar { border-bottom: 1px solid %1; }").arg(sep.name(QColor::HexRgb)));

    const QString tabCss = QStringLiteral(
        "QToolButton { border: none; border-radius: 5px; padding: 4px 10px; color: %1; background: transparent; font-weight: 500; }"
        "QToolButton:hover { background: %2; color: %3; }"
        "QToolButton:checked { background: %4; color: %3; font-weight: 600; }")
        .arg(muted.name(QColor::HexArgb), hoverBg.name(QColor::HexArgb),
             text.name(QColor::HexArgb), activeBg.name(QColor::HexArgb));
    m_destTabContainer->setStyleSheet(tabCss);

    m_pageStatus->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    m_detailStatus->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));

    const auto repolish = [](QWidget *w) {
        if (w == nullptr) return;
        if (w->style() != nullptr) {
            w->style()->unpolish(w);
            w->style()->polish(w);
        }
        w->update();
    };
    repolish(this);
    repolish(m_headerBar);
    repolish(m_overflowBtn);
    repolish(m_pageScroll);
    if (m_pageScroll) repolish(m_pageScroll->viewport());
    repolish(m_detailScroll);
    if (m_detailScroll) repolish(m_detailScroll->viewport());

    const QString primaryBtnCss = QStringLiteral(
        "QPushButton { background: %1; color: %2; border: none; border-radius: 5px; padding: 6px 18px; font-weight: 600; }")
        .arg(accent.name(QColor::HexRgb), highlightedText.name(QColor::HexRgb));
    const QString outlineBtnCss = QStringLiteral(
        "QToolButton { border: 1px solid %1; border-radius: 5px; padding: 5px 11px; font-weight: 600; }"
        "QToolButton:hover { background: %2; }"
        "QToolButton::menu-indicator { image: none; width: 0px; }")
        .arg(sep.name(QColor::HexRgb), outlineHoverBg.name(QColor::HexArgb));
    const QString dividerCss = QStringLiteral("color: %1;").arg(sep.name(QColor::HexRgb));

    for (QWidget *child : findChildren<QWidget *>()) {
        if (const QVariant alphaVar = child->property("catalogueMutedAlpha"); alphaVar.isValid()) {
            const double alpha = alphaVar.toDouble();
            if (alpha > 0.0) {
                QColor col = text;
                col.setAlphaF(static_cast<float>(alpha));
                child->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(col.name(QColor::HexArgb)));
            }
        }
        if (child->property("cataloguePrimaryButton").toBool()) {
            child->setStyleSheet(primaryBtnCss);
        } else if (child->property("catalogueOutlineButton").toBool()) {
            child->setStyleSheet(outlineBtnCss);
        } else if (child->property("catalogueDivider").toBool()) {
            child->setStyleSheet(dividerCss);
        }
        if (auto *lbl = qobject_cast<QLabel *>(child)) {
            const int placeholderSide = lbl->property("cataloguePlaceholderSide").toInt();
            if (placeholderSide > 0) {
                QPixmap placeholder(placeholderSide, placeholderSide);
                placeholder.fill(Qt::transparent);
                QPainter p(&placeholder);
                p.setRenderHint(QPainter::Antialiasing, true);
                paintPlaceholderCover(&p, QRectF(0, 0, placeholderSide, placeholderSide), pal, 8.0);
                lbl->setPixmap(placeholder);
            }
        }
        if (auto *dotLbl = dynamic_cast<MutedDotLabel *>(child)) {
            dotLbl->update();
        }
        if (auto *table = qobject_cast<CatalogueTrackTable *>(child)) {
            table->refreshTheme();
        } else if (auto *list = qobject_cast<QListWidget *>(child)) {
            repolish(list);
            repolish(list->viewport());
        }
    }

    m_refreshingTheme = false;
}

void ExtensionCatalogueView::setExtensions(const QVector<ExtensionStatus> &extensions)
{
    // Invalidate cached tabs for any extension whose state/account/connection changed.
    for (const auto &ext : extensions) {
        const auto prev = std::ranges::find(m_allExtensions, ext.id, &ExtensionStatus::id);
        if (prev != m_allExtensions.end()
            && extensionAccountSignature(*prev) != extensionAccountSignature(ext)) {
            evictCachedTabsForExtension(ext.id);
            ExtensionCoverRegistry::instance().clearExtension(ext.id);
        }
    }
    m_allExtensions = extensions;
    if (m_extension.isEmpty()) return;
    const auto it = std::ranges::find(extensions, m_extension, &ExtensionStatus::id);
    if (it == extensions.end()) {
        evictCachedTabsForExtension(m_extension);
        ExtensionCoverRegistry::instance().clearExtension(m_extension);
        m_rememberedDetail.reset();
        m_rememberedSearchQuery.clear();
        m_routeStaleOnResume = true;
        return;
    }
    m_destinations = it->destinations;
    m_actions = it->actions;
    const QString newSig = extensionAccountSignature(*it);
    const bool accountChanged = (m_accountLabel != it->accountLabel || m_accountHandle != it->accountHandle);
    if (newSig != m_accountSignature) {
        evictCachedTabsForExtension(m_extension);
        ExtensionCoverRegistry::instance().clearExtension(m_extension);
        m_accountSignature = newSig;
        m_rememberedDetail.reset();
        m_rememberedSearchQuery.clear();
        m_routeStaleOnResume = true;
    } else if (!extensionCanInvokeActions(it->state)) {
        m_routeStaleOnResume = true;
    }
    m_accountLabel = it->accountLabel;
    m_accountHandle = it->accountHandle;
    if (accountChanged) rebuildAccountControls();
    rebuildOverflowMenu();
}

void ExtensionCatalogueView::open(const ExtensionStatus &extension, const ExtensionDestination &destination)
{
    loadPreferences();
    m_suspended = false;
    m_routeStaleOnResume = false;
    m_detailHistory.clear();
    m_pendingDetailOpen.reset();
    m_rememberedDetail.reset();
    m_rememberedSearchQuery.clear();
    m_pendingSearchQuery.clear();
    const QString newSig = extensionAccountSignature(extension);
    const bool sameTarget = (m_extension == extension.id && m_destination == destination.id
                             && m_accountSignature == newSig);

    // Clicking the already-active browse tab acts as an explicit refresh.
    if (sameTarget && m_ready && !m_opening && !m_pageLoading
        && m_stack->currentWidget() == m_page
        && std::holds_alternative<Browse>(m_pageQuery)) {
        evictCachedTabByKey(tabCacheKey(extension.id, destination.id));
        reopen(true);
        return;
    }

    // Persist current browse tab into cache before switching away (unless in-flight or different state).
    if (!m_route.isNull()) {
        if (m_opening || m_pageLoading) {
            closeActiveRoute();
        } else {
            if (m_stack->currentWidget() == m_detail && m_client) {
                m_client->closeCatalogueDetail(m_route);
            }
            if (saveCurrentTabToCache()) {
                m_route = {};
                m_session = {};
                m_ready = false;
                m_detailLoading = false;
                clearPage();
                clearDetail();
                m_stack->setCurrentWidget(m_page);
            } else {
                closeActiveRoute();
            }
        }
    }

    if (m_extension == extension.id && m_accountSignature != newSig) {
        evictCachedTabsForExtension(extension.id);
    }

    m_extension = extension.id;
    m_extensionName = extension.name;
    m_destination = destination.id;
    m_destinations = extension.destinations;
    m_actions = extension.actions;
    m_accountLabel = extension.accountLabel;
    m_accountHandle = extension.accountHandle;
    m_accountSignature = newSig;
    m_account.clear();
    m_title->setText(m_destinations.size() > 1 ? extension.name : u"%1: %2"_s.arg(extension.name, destination.label));
    m_search->clear();
    rebuildDestinationTabs();
    rebuildAccountControls();
    rebuildOverflowMenu();

    reopen(false);
    m_back->setFocus(Qt::OtherFocusReason);
}

void ExtensionCatalogueView::resumeOrOpen(const ExtensionStatus &extension, const ExtensionDestination &fallbackDestination)
{
    loadPreferences();
    const QString newSig = extensionAccountSignature(extension);
    const bool sameExtension = (m_extension == extension.id && m_accountSignature == newSig);
    const bool onDetail = m_stack->currentWidget() == m_detail;
    const bool hasLiveView = m_ready && !m_route.isNull() && !m_routeStaleOnResume
        && !m_opening && !m_pageLoading
        && (onDetail ? m_detailRoot.has_value() : m_hasRenderedPage);

    if (sameExtension && hasLiveView) {
        m_suspended = false;
        m_extensionName = extension.name;
        m_destinations = extension.destinations;
        m_actions = extension.actions;
        const bool accountChanged = (m_accountLabel != extension.accountLabel || m_accountHandle != extension.accountHandle);
        m_accountLabel = extension.accountLabel;
        m_accountHandle = extension.accountHandle;
        if (accountChanged) rebuildAccountControls();
        rebuildOverflowMenu();
        controls();
        applyTheme();
        touchInteraction();
        queueCovers();
        return;
    }

    if (sameExtension && (!m_destination.isEmpty() || m_rememberedDetail.has_value() || !m_rememberedSearchQuery.isEmpty())) {
        const auto savedDetail = m_rememberedDetail;
        const QString savedSearch = m_rememberedSearchQuery;
        ExtensionDestination targetDest = fallbackDestination;
        if (!m_destination.isEmpty()) {
            const auto found = std::ranges::find(extension.destinations, m_destination, &ExtensionDestination::id);
            if (found != extension.destinations.end()) {
                targetDest = *found;
            }
        }
        open(extension, targetDest);
        if (savedDetail) {
            if (m_ready && !m_route.isNull()) {
                DetailHistoryEntry target = *savedDetail;
                if (!target.preserveService && !m_items.isEmpty() && !m_items.first().source.ref.service.isEmpty()) {
                    target.ref.service = m_items.first().source.ref.service;
                }
                requestDetailRef(target.ref, target.kind, target.title, false, target.accountPin);
            } else {
                m_pendingDetailOpen = savedDetail;
            }
        } else if (!savedSearch.isEmpty()) {
            m_search->setText(savedSearch);
            if (m_ready && !m_route.isNull()) {
                requestPage(ExtensionCatalogue::Search{savedSearch, {}});
            } else {
                m_pendingSearchQuery = savedSearch;
            }
        }
        return;
    }

    open(extension, fallbackDestination);
}

ExtensionCatalogue::Reference ExtensionCatalogueView::detailReferenceForItem(
    const ExtensionStatus &extension, const ServiceRoutingTable *routing,
    ExtensionCatalogue::SubjectKind kind, const QString &itemKey,
    bool *hasDeclaredServiceOut)
{
    const QString kindName = subjectKindName(kind);
    auto declared = extension.serviceItemFor(kindName);
    if (!declared && routing) declared = routing->serviceItem(extension.id, kindName);

    QString service;
    QString itemType;
    bool hasDeclaredService = false;
    if (declared) {
        service = declared->service;
        itemType = declared->item;
        hasDeclaredService = true;
    } else {
        service = extension.primaryService();
        if (service.isEmpty() && routing) service = routing->primaryService(extension.id);
        hasDeclaredService = !service.isEmpty();
        if (service.isEmpty())
            service = extension.id == u"org.muzaiten.ytm"_s ? u"ytm"_s : extension.id;
        itemType = u"playlist"_s;
        switch (kind) {
        case SubjectKind::Release: itemType = u"release"_s; break;
        case SubjectKind::ReleaseGroup: itemType = u"release-group"_s; break;
        case SubjectKind::Artist: itemType = u"artist"_s; break;
        case SubjectKind::Recording: itemType = u"recording"_s; break;
        case SubjectKind::Track: itemType = u"track"_s; break;
        case SubjectKind::Work: itemType = u"work"_s; break;
        case SubjectKind::Playlist: itemType = u"playlist"_s; break;
        case SubjectKind::Genre: itemType = u"genre"_s; break;
        case SubjectKind::Link: itemType = u"link"_s; break;
        }
    }
    if (hasDeclaredServiceOut) *hasDeclaredServiceOut = hasDeclaredService;
    return Reference{service, itemType, itemKey};
}

void ExtensionCatalogueView::openItemDetail(const ExtensionStatus &extension, ExtensionCatalogue::SubjectKind kind,
                                            const QString &itemKey, const QString &displayTitle, const QString &accountPin)
{
    if (extension.id.isEmpty() || itemKey.isEmpty()) return;
    const auto routing = m_client ? m_client->serviceRouting() : ServiceRoutingTable::empty();
    bool hasDeclaredService = false;
    Reference ref = detailReferenceForItem(extension, routing.get(), kind, itemKey, &hasDeclaredService);
    if (m_extension == extension.id && m_ready && !m_route.isNull() && !m_routeStaleOnResume) {
        m_suspended = false;
        m_rememberedDetail.reset();
        if (!hasDeclaredService) {
            if (!m_items.isEmpty() && !m_items.first().source.ref.service.isEmpty()) {
                ref.service = m_items.first().source.ref.service;
            } else if (m_detailRoot && !m_detailRoot->source.ref.service.isEmpty()) {
                ref.service = m_detailRoot->source.ref.service;
            }
        }
        requestDetailRef(ref, kind, displayTitle, true, accountPin);
        return;
    }
    const ExtensionDestination dest = !extension.destinations.isEmpty()
        ? extension.destinations.first()
        : ExtensionDestination{u"home"_s, u"Home"_s};
    open(extension, dest);
    if (m_ready && !m_route.isNull()) {
        if (!hasDeclaredService && !m_items.isEmpty() && !m_items.first().source.ref.service.isEmpty()) {
            ref.service = m_items.first().source.ref.service;
        }
        requestDetailRef(ref, kind, displayTitle, false, accountPin);
    } else {
        m_pendingDetailOpen = DetailHistoryEntry{ref, kind, displayTitle, hasDeclaredService, accountPin};
    }
}

void ExtensionCatalogueView::rebuildDestinationTabs()
{
    clearLayout(m_destTabLayout);
    const bool showTabs = m_destinations.size() > 1;
    m_destTabContainer->setVisible(showTabs);
    if (!showTabs) return;

    const auto cfgIt = m_destTabConfigs.constFind(m_extension);
    QVector<ExtensionDestination> ordered;
    if (cfgIt != m_destTabConfigs.cend()) {
        for (const auto &id : cfgIt->order) {
            const auto found = std::ranges::find(m_destinations, id, &ExtensionDestination::id);
            if (found != m_destinations.end()) ordered.append(*found);
        }
        for (const auto &d : m_destinations) {
            if (!std::ranges::any_of(ordered, [&](const auto &x) { return x.id == d.id; })) {
                ordered.append(d);
            }
        }
    } else {
        ordered = m_destinations;
    }

    const QSet<QString> hidden = (cfgIt != m_destTabConfigs.cend()) ? cfgIt->hidden : QSet<QString>{};
    int visibleCount = 0;
    for (const auto &d : ordered) {
        if (!hidden.contains(d.id) || d.id == m_destination) ++visibleCount;
    }

    for (const auto &dest : ordered) {
        if (visibleCount > 0 && hidden.contains(dest.id) && dest.id != m_destination) continue;
        auto *tab = new QToolButton(m_destTabContainer);
        QString label = dest.label;
        label.replace(QLatin1Char('&'), QStringLiteral("&&"));
        tab->setText(label);
        tab->setCheckable(true);
        tab->setChecked(dest.id == m_destination);
        tab->setAutoRaise(true);
        tab->setCursor(Qt::PointingHandCursor);
        tab->setFixedHeight(28);
        connect(tab, &QToolButton::clicked, this, [this, destId = dest.id] {
            touchInteraction();
            if (destId == m_destination && m_stack->currentWidget() == m_page
                && std::holds_alternative<Browse>(m_pageQuery)) {
                evictCachedTabByKey(tabCacheKey(m_extension, m_destination));
                reopen(true);
                return;
            }
            emit destinationRequested(m_extension, destId);
        });
        m_destTabLayout->addWidget(tab);
    }
}

void ExtensionCatalogueView::openCustomizeDestTabsDialog()
{
    if (m_destinations.size() <= 1) return;
    QDialog dlg(this);
    dlg.setWindowTitle(u"Customize extension tabs"_s);
    dlg.resize(340, 320);

    auto *layout = new QVBoxLayout(&dlg);
    auto *hint = new QLabel(
        u"Drag tabs to reorder them. Uncheck a tab to hide it from the extension header."_s, &dlg);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *list = new QListWidget(&dlg);
    list->setDragDropMode(QAbstractItemView::InternalMove);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    OverlayScrollBar::install(list, Qt::Vertical);
    SmoothScroller::install(list, Qt::Vertical);
    layout->addWidget(list, 1);

    const auto cfgIt = m_destTabConfigs.constFind(m_extension);
    QVector<ExtensionDestination> ordered;
    if (cfgIt != m_destTabConfigs.cend()) {
        for (const auto &id : cfgIt->order) {
            const auto found = std::ranges::find(m_destinations, id, &ExtensionDestination::id);
            if (found != m_destinations.end()) ordered.append(*found);
        }
        for (const auto &d : m_destinations) {
            if (!std::ranges::any_of(ordered, [&](const auto &x) { return x.id == d.id; })) ordered.append(d);
        }
    } else {
        ordered = m_destinations;
    }
    const QSet<QString> hidden = (cfgIt != m_destTabConfigs.cend()) ? cfgIt->hidden : QSet<QString>{};

    for (const auto &d : ordered) {
        auto *item = new QListWidgetItem(d.label, list);
        item->setData(Qt::UserRole, d.id);
        item->setFlags((item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsDragEnabled)
                       & ~Qt::ItemIsDropEnabled);
        item->setCheckState(hidden.contains(d.id) ? Qt::Unchecked : Qt::Checked);
    }

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked, &dlg, [list, this] {
        list->clear();
        for (const auto &d : m_destinations) {
            auto *item = new QListWidgetItem(d.label, list);
            item->setData(Qt::UserRole, d.id);
            item->setFlags((item->flags() | Qt::ItemIsUserCheckable | Qt::ItemIsDragEnabled)
                           & ~Qt::ItemIsDropEnabled);
            item->setCheckState(Qt::Checked);
        }
    });
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);

    if (dlg.exec() != QDialog::Accepted) return;

    DestTabConfig cfg;
    int checkedCount = 0;
    for (int i = 0; i < list->count(); ++i) {
        const auto *it = list->item(i);
        const QString id = it->data(Qt::UserRole).toString();
        cfg.order.append(id);
        if (it->checkState() == Qt::Checked) ++checkedCount;
        else cfg.hidden.insert(id);
    }
    if (checkedCount == 0) cfg.hidden.clear();
    m_destTabConfigs.insert(m_extension, std::move(cfg));
    saveDestTabConfigs();
    rebuildDestinationTabs();
}

void ExtensionCatalogueView::openCustomizeShelvesDialog()
{
    if (m_discoveredPageShelves.isEmpty()) return;
    QDialog dlg(this);
    dlg.setWindowTitle(u"Customize page shelves"_s);
    dlg.resize(360, 320);

    auto *layout = new QVBoxLayout(&dlg);
    auto *hint = new QLabel(
        u"Choose which shelves to display on this page. Hidden shelves can be turned back on here at any time."_s, &dlg);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto *list = new QListWidget(&dlg);
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    OverlayScrollBar::install(list, Qt::Vertical);
    SmoothScroller::install(list, Qt::Vertical);
    layout->addWidget(list, 1);

    const QString key = pagePrefsKey();
    const QSet<QString> hidden = m_hiddenSectionsByPage.value(key);
    for (const auto &shelf : m_discoveredPageShelves) {
        auto *item = new QListWidgetItem(shelf.second, list);
        item->setData(Qt::UserRole, shelf.first);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(hidden.contains(shelf.first) ? Qt::Unchecked : Qt::Checked);
    }

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    if (auto *restore = buttons->button(QDialogButtonBox::RestoreDefaults)) {
        restore->setText(u"Show all"_s);
        connect(restore, &QPushButton::clicked, &dlg, [list] {
            for (int i = 0; i < list->count(); ++i) list->item(i)->setCheckState(Qt::Checked);
        });
    }
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);

    if (dlg.exec() != QDialog::Accepted) return;

    QSet<QString> nextHidden;
    for (int i = 0; i < list->count(); ++i) {
        const auto *it = list->item(i);
        if (it->checkState() != Qt::Checked) nextHidden.insert(it->data(Qt::UserRole).toString());
    }
    if (nextHidden.isEmpty()) m_hiddenSectionsByPage.remove(key);
    else m_hiddenSectionsByPage.insert(key, std::move(nextHidden));
    saveHiddenSections();
    rerenderCurrentPage();
}

void ExtensionCatalogueView::rebuildAccountControls()
{
    const bool hasAccountIdentity = !m_accountLabel.isEmpty();
    m_accountSwitcher->setVisible(hasAccountIdentity);
    m_accounts->setVisible(!hasAccountIdentity || !m_ready);
    if (hasAccountIdentity) {
        QString text = m_accountLabel;
        if (text.size() > 26) text = text.left(25) + u"…"_s;
        text.replace(QLatin1Char('&'), QStringLiteral("&&"));
        m_accountSwitcher->setText(text);
        m_accountSwitcher->setToolTip(m_accountHandle.isEmpty()
            ? m_accountLabel
            : u"%1 (%2)"_s.arg(m_accountLabel, m_accountHandle));
        if (!m_accountSwitcher->menu()) {
            auto *menu = new QMenu(m_accountSwitcher);
            connect(menu, &QMenu::aboutToShow, this, &ExtensionCatalogueView::populateAccountMenu);
            m_accountSwitcher->setMenu(menu);
        }
    }
}

void ExtensionCatalogueView::populateAccountMenu()
{
    auto *menu = m_accountSwitcher->menu();
    if (!menu) return;
    menu->clear();
    if (!m_accountLabel.isEmpty()) {
        auto *hdr = menu->addAction(m_accountHandle.isEmpty()
            ? m_accountLabel
            : u"%1 (%2)"_s.arg(m_accountLabel, m_accountHandle));
        hdr->setEnabled(false);
        menu->addSeparator();
    }
    auto *loading = menu->addAction(u"Loading channels…"_s);
    loading->setEnabled(false);
    menu->addSeparator();
    menu->addAction(u"Manage extension and sign-in…"_s, this, [this] {
        emit accountsRequested(m_extension, m_account);
    });

    if (!m_client || m_extension.isEmpty()) return;
    const QPointer<QMenu> menuPtr(menu);
    const QString extId = m_extension;
    m_client->listExtensionAccounts(this, extId,
        [this, menuPtr, extId](Async::Result<QVector<ExtensionAccountEntry>> res) {
            if (!menuPtr || extId != m_extension) return;
            menuPtr->clear();
            if (res.ok() && !res.value->isEmpty()) {
                for (const auto &acct : *res.value) {
                    QString title = acct.label.isEmpty() ? acct.id : acct.label;
                    if (!acct.handle.isEmpty()) title += u"  (" + acct.handle + u")";
                    title.replace(QLatin1Char('&'), QStringLiteral("&&"));
                    auto *act = menuPtr->addAction(title);
                    act->setCheckable(true);
                    act->setChecked(acct.active);
                    connect(act, &QAction::triggered, this, [this, extId, acct] {
                        if (!m_client || acct.active) return;
                        setStatus(m_pageStatus, u"Switching channel to %1…"_s.arg(acct.label));
                        m_client->switchExtensionAccount(this, extId, acct.id, acct.label, acct.handle,
                            [this, extId, acct](Async::Result<QJsonObject> switched) {
                                if (extId != m_extension) return;
                                if (!switched.ok()) {
                                    const QString msg = (switched.error.code == u"needs_sign_in"_s
                                                         || switched.error.code == u"auth_expired"_s)
                                        ? failure(switched.error.code)
                                        : u"Could not switch channel."_s;
                                    setStatus(m_pageStatus, msg);
                                    return;
                                }
                                evictCachedTabsForExtension(extId);
                                m_accountLabel = acct.label;
                                m_accountHandle = acct.handle;
                                rebuildAccountControls();
                                reopen(true);
                            });
                    });
                }
                menuPtr->addSeparator();
            }
            menuPtr->addAction(u"Manage extension and sign-in…"_s, this, [this] {
                emit accountsRequested(m_extension, m_account);
            });
        });
}

void ExtensionCatalogueView::rebuildOverflowMenu()
{
    auto *menu = new QMenu(m_overflowBtn);
    menu->addAction(u"Refresh"_s, this, [this] {
        touchInteraction();
        if (!m_ready) {
            evictCachedTabByKey(tabCacheKey(m_extension, m_destination));
            reopen(true);
        } else if (m_stack->currentWidget() == m_detail && m_detailRoot) {
            requestDetail(*m_detailRoot);
        } else {
            evictCachedTabByKey(tabCacheKey(m_extension, m_destination));
            if (std::holds_alternative<Browse>(m_pageQuery)) reopen(true);
            else requestPage(m_pageQuery);
        }
    });
    if (m_destinations.size() > 1) {
        menu->addAction(u"Customize extension tabs…"_s, this, &ExtensionCatalogueView::openCustomizeDestTabsDialog);
    }
    if (!m_discoveredPageShelves.isEmpty() && m_stack->currentWidget() == m_page
        && std::holds_alternative<Browse>(m_pageQuery)) {
        menu->addAction(u"Customize page shelves…"_s, this, &ExtensionCatalogueView::openCustomizeShelvesDialog);
    }
    bool addedAction = false;
    for (const auto &act : m_actions) {
        if (act.placement == u"extensions-menu"_s) {
            if (!addedAction) { menu->addSeparator(); addedAction = true; }
            QString text = act.label;
            text.replace(QLatin1Char('&'), QStringLiteral("&&"));
            menu->addAction(text, this, [this, act] {
                emit extensionActionRequested(m_extension, act);
            });
        }
    }
    menu->addSeparator();
    menu->addAction(u"Manage extensions…"_s, this, [this] {
        emit accountsRequested(m_extension, m_account);
    });
    if (auto *old = m_overflowBtn->menu()) old->deleteLater();
    m_overflowBtn->setMenu(menu);
}

bool ExtensionCatalogueView::hasCatalogueAction(const QString &actionId) const
{
    return std::ranges::any_of(m_actions, [&](const ExtensionAction &a) {
        return a.id == actionId && a.catalogue.has_value();
    });
}

void ExtensionCatalogueView::reopen(bool forceRefresh)
{
    touchInteraction();
    pruneExpiredCachedTabs();

    if (!forceRefresh) {
        const QString key = tabCacheKey(m_extension, m_destination);
        for (qsizetype i = 0; i < m_tabCache.size(); ++i) {
            if (m_tabCache.at(i).key == key) {
                CachedTab restored = m_tabCache.takeAt(i);
                m_route = restored.route;
                m_serial = std::max(m_serial, restored.serial);
                m_session = restored.session;
                m_account = restored.session.connection.id;
                m_pageQuery = restored.pageQuery;
                m_ready = true;
                m_opening = false;
                m_pageLoading = false;
                m_pageAppending = false;
                clearPage();
                clearDetail();
                m_stack->setCurrentWidget(m_page);
                m_pageCovers.serial = restored.serial;
                m_pageResolvedCovers = std::move(restored.resolvedCovers);
                displayPage(restored.page, restored.presentation, false);
                controls();
                rebuildOverflowMenu();
                const int savedY = restored.scrollY;
                QTimer::singleShot(0, this, [this, savedY] {
                    if (m_pageScroll) m_pageScroll->verticalScrollBar()->setValue(savedY);
                    queueCovers();
                });
                return;
            }
        }
    }

    closeActiveRoute();
    m_route = QUuid::createUuid();
    m_opening = true;
    m_pageLoading = true;
    m_pageQuery = Browse{m_destination, {}};
    setStatus(m_pageStatus, u"Loading catalogue…"_s);
    controls();
    if (m_client) m_client->openCatalogue(m_route, ++m_serial, m_extension, m_destination);
}

void ExtensionCatalogueView::suspend()
{
    if (m_route.isNull()) return;
    if (m_opening || m_pageLoading) {
        // Cancel any in-flight page load immediately on view exit.
        closeActiveRoute();
        return;
    }
    if (m_detailLoading) {
        // Cancel an in-flight detail fetch while keeping the settled browse page intact.
        ++m_serial;
        if (m_client) m_client->closeCatalogueDetail(m_route);
        clearDetail();
        m_stack->setCurrentWidget(m_page);
    } else if (m_detailLoadingMore) {
        ++m_serial;
        m_detailLoadingMore = false;
        updateDetailFooter();
    }

    m_suspended = true;
    if (m_stack->currentWidget() == m_detail && m_detailRoot) {
        QString title = itemTitle(*m_detailRoot);
        if ((title == u"Playlist"_s || title == u"Album"_s || title == u"Title unavailable"_s)
            && !m_requestedDetailTitle.isEmpty()) {
            title = m_requestedDetailTitle;
        }
        m_rememberedDetail = DetailHistoryEntry{m_detailRoot->source.ref, m_detailRoot->kind, title, true, m_detailAccountPin};
    } else {
        m_rememberedDetail.reset();
    }
    if (std::holds_alternative<ExtensionCatalogue::Search>(m_pageQuery)) {
        m_rememberedSearchQuery = std::get<ExtensionCatalogue::Search>(m_pageQuery).query;
    } else {
        m_rememberedSearchQuery.clear();
    }
}

void ExtensionCatalogueView::leave()
{
    m_suspended = false;
    m_routeStaleOnResume = false;
    m_rememberedDetail.reset();
    m_rememberedSearchQuery.clear();
    m_pendingSearchQuery.clear();
    closeActiveRoute();
    clearAllCachedTabs();
}

void ExtensionCatalogueView::clearPage()
{
    ++m_pageGeneration;
    m_pageCovers = {};
    m_pageResolvedCovers.clear();
    m_next = {};
    m_items.clear();
    m_lastPage = {};
    m_lastPresentation = {};
    m_pageFailed = false;
    m_hasRenderedPage = false;
    m_pageSections.clear();
    m_discoveredPageShelves.clear();
    m_pageTrailingSpacer.clear();
    m_pageTrackTables.clear();
    m_likedTrackTable.clear();
    m_likedCountLabel.clear();
    m_likedLoadMoreBtn.clear();
    m_pageListWidgets.clear();
    m_listFocus.clear();
    clearLayout(m_results);
}

void ExtensionCatalogueView::clearDetail()
{
    ++m_detailRootGeneration;
    m_detailCovers = {};
    m_detailRoot.reset();
    m_detailItems.clear();
    m_detailNext = {};
    m_detailTotalCount.reset();
    m_detailDynamic = false;
    m_detailLoading = false;
    m_detailLoadingMore = false;
    m_detailLoadFailed = false;
    m_detailHeroMeta.clear();
    m_detailHeroClip.clear();
    if (m_detailUnifiedScroller) m_detailUnifiedScroller->cancel();
    m_detailUnifiedScroller.clear();
    m_detailTable.clear();
    m_detailTrackTables.clear();
    m_detailListWidgets.clear();
    m_detailFooterWidget.clear();
    m_detailCountLabel.clear();
    m_detailLoadMoreBtn.clear();
    clearLayout(m_detailResults);
}

void ExtensionCatalogueView::controls()
{
    const bool list = m_stack->currentWidget() == m_page;
    const bool searching = std::holds_alternative<ExtensionCatalogue::Search>(m_pageQuery);
    m_browse->setVisible(list && searching);
    m_browse->setEnabled(list && !m_opening);
    m_search->setEnabled(m_ready);
    m_find->setEnabled(m_ready && !m_search->text().trimmed().isEmpty());
    const bool hasInlineLoadMore = !m_likedLoadMoreBtn.isNull();
    m_nextButton->setEnabled(list && !hasInlineLoadMore && !m_next.isNull() && !m_pageAppending);
    m_nextButton->setVisible(list && !hasInlineLoadMore && (!m_items.isEmpty() || !m_next.isNull()));
    rebuildAccountControls();
}

void ExtensionCatalogueView::requestPage(Query query, bool appendChunk)
{
    if (!m_ready || !m_client) return;
    touchInteraction();
    if (!appendChunk) {
        m_detailHistory.clear();
        m_pendingDetailOpen.reset();
        m_rememberedDetail.reset();
        m_pendingSearchQuery.clear();
        clearPage();
        clearDetail();
        m_stack->setCurrentWidget(m_page);
        setStatus(m_pageStatus, u"Loading results…"_s);
        m_pageQuery = query;
        m_pageLoading = true;
        m_pageAppending = false;
    } else {
        m_pageAppending = true;
    }
    controls();
    m_client->queryCatalogue(m_route, ++m_serial, std::move(query));
}

void ExtensionCatalogueView::loadMoreLikedTracks()
{
    if (!m_ready || !m_client || m_pageAppending || m_next.isNull()) return;
    if (m_destination != u"liked"_s || !std::holds_alternative<Browse>(m_pageQuery)) return;
    requestPage(Browse{m_destination, m_next}, true);
    updateLikedFooter();
}

void ExtensionCatalogueView::requestDetail(const Item &item)
{
    QString title = fact(item.fields.title);
    if (title.isEmpty()) title = fact(item.fields.name);
    requestDetailRef(item.source.ref, item.kind, title, true);
}

void ExtensionCatalogueView::requestDetailRef(const Reference &ref, SubjectKind kind,
                                              const QString &title, bool pushHistory, const QString &accountPin)
{
    if (!m_ready || !m_client || ref.key.isEmpty()) return;
    touchInteraction();
    if (m_stack->currentWidget() == m_page) {
        m_listFocus = focusWidget();
        m_detailHistory.clear();
    } else if (pushHistory && m_detailRoot) {
        if (m_detailRoot->source.ref == ref && m_detailRoot->kind == kind && m_detailAccountPin == accountPin) return;
        QString prevTitle = itemTitle(*m_detailRoot);
        if ((prevTitle == u"Playlist"_s || prevTitle == u"Album"_s || prevTitle == u"Title unavailable"_s)
            && !m_requestedDetailTitle.isEmpty()) {
            prevTitle = m_requestedDetailTitle;
        }
        m_detailHistory.append({m_detailRoot->source.ref, m_detailRoot->kind, prevTitle, true, m_detailAccountPin});
        if (m_detailHistory.size() > 16) m_detailHistory.removeFirst();
    }
    m_requestedDetailTitle = title;
    clearDetail();
    m_detailAccountPin = accountPin;
    m_detailLoading = true;
    m_stack->setCurrentWidget(m_detail);
    setStatus(m_detailStatus, u"Loading…"_s);
    controls();
    m_back->setFocus(Qt::OtherFocusReason);
    const int initialLimit = (kind == SubjectKind::Release || kind == SubjectKind::ReleaseGroup) ? 200 : 50;
    m_client->queryCatalogue(m_route, ++m_serial, Detail{ref, kind, {}, initialLimit}, accountPin);
}

void ExtensionCatalogueView::loadMoreDetailTracks()
{
    if (!m_ready || !m_client || m_detailLoadingMore || m_detailNext.isNull() || !m_detailRoot) return;
    touchInteraction();
    m_detailLoadingMore = true;
    m_detailLoadFailed = false;
    updateDetailFooter();
    const int chunkLimit = (m_detailRoot->kind == SubjectKind::Release || m_detailRoot->kind == SubjectKind::ReleaseGroup)
        ? 200 : 50;
    m_client->queryCatalogue(m_route, ++m_serial, Detail{m_detailRoot->source.ref, m_detailRoot->kind, m_detailNext, chunkLimit}, m_detailAccountPin);
}

void ExtensionCatalogueView::back()
{
    touchInteraction();
    if (m_stack->currentWidget() == m_page) { emit backRequested(); return; }
    if (!m_detailHistory.isEmpty() && m_ready && m_client) {
        const DetailHistoryEntry prev = m_detailHistory.takeLast();
        requestDetailRef(prev.ref, prev.kind, prev.title, false, prev.accountPin);
        return;
    }
    ++m_serial;
    if (m_client) m_client->closeCatalogueDetail(m_route);
    m_rememberedDetail.reset();
    clearDetail();
    m_stack->setCurrentWidget(m_page);
    controls();
    rebuildOverflowMenu();
    if (m_listFocus) m_listFocus->setFocus(Qt::OtherFocusReason);
    queueCovers();
}

void ExtensionCatalogueView::accept(Update update)
{
    if (update.route != m_route) {
        // If an unsolicited failure arrives for a cached route, evict that cached tab cleanly.
        if (!update.reply.ok()) {
            for (qsizetype i = m_tabCache.size() - 1; i >= 0; --i) {
                if (m_tabCache.at(i).route == update.route) {
                    m_tabCache.removeAt(i);
                }
            }
        }
        return;
    }
    if (update.serial && update.serial != m_serial) return;
    m_opening = false;
    m_pageLoading = false;
    m_detailLoading = false;
    const bool wasAppending = std::exchange(m_pageAppending, false);
    const bool detail = m_stack->currentWidget() == m_detail;
    if (!update.reply.ok()) {
        const bool wasDetailLoadMore = std::exchange(m_detailLoadingMore, false);
        if (wasDetailLoadMore) m_detailLoadFailed = true;
        m_pendingDetailOpen.reset();
        m_pendingSearchQuery.clear();
        if (!update.serial) {
            evictCachedTabsForExtension(m_extension);
            m_ready = false;
            m_session = {};
            m_detailHistory.clear();
            clearPage();
            clearDetail();
            m_stack->setCurrentWidget(m_page);
            if (!m_suspended && isVisible()) {
                m_back->setFocus(Qt::OtherFocusReason);
            }
        }
        m_pageFailed = !detail;
        setStatus(detail && update.serial ? m_detailStatus : m_pageStatus, failure(update.reply.error.code));
        updateDetailFooter();
        updateLikedFooter();
        controls();
        return;
    }
    auto result = std::move(*update.reply.value);
    m_session = result.session;
    m_account = result.session.connection.id;
    m_ready = true;
    touchInteraction();
    if (auto *page = std::get_if<Page>(&result.content)) {
        m_pageCovers.serial = update.serial;
        if (!wasAppending) m_pageResolvedCovers.clear();
        displayPage(std::move(*page), result.presentation, wasAppending);
        if (m_pendingDetailOpen) {
            DetailHistoryEntry target = *m_pendingDetailOpen;
            m_pendingDetailOpen.reset();
            if (!target.preserveService && !m_items.isEmpty() && !m_items.first().source.ref.service.isEmpty()) {
                target.ref.service = m_items.first().source.ref.service;
            }
            requestDetailRef(target.ref, target.kind, target.title, false, target.accountPin);
            return;
        }
        if (!m_pendingSearchQuery.isEmpty()) {
            const QString queryText = std::exchange(m_pendingSearchQuery, {});
            m_search->setText(queryText);
            requestPage(ExtensionCatalogue::Search{queryText, {}});
            return;
        }
    } else {
        const bool appendChunk = m_detailLoadingMore && m_detailRoot.has_value();
        m_detailLoadingMore = false;
        m_detailLoadFailed = false;
        displayDetail(update.serial, std::get<Item>(result.content), result.presentation,
                      result.detailItems, result.detailNext, result.detailTotalCount,
                      result.detailDynamic, appendChunk);
    }
    controls();
    rebuildOverflowMenu();
    queueCovers();
}

void ExtensionCatalogueView::displayPage(Page page, const Presentation &presentation, bool appendChunk)
{
    if (appendChunk && m_likedTrackTable && m_destination == u"liked"_s) {
        const int startIdx = static_cast<int>(m_items.size());
        const QVector<Item> incoming = page.items;
        m_items.append(incoming);
        m_next = page.next;
        m_lastPage.items = m_items;
        m_lastPage.next = m_next;
        if (page.totalCount) m_lastPage.totalCount = page.totalCount;

        // Re-queue covers whose previous in-flight request was superseded by the new serial.
        for (auto &cover : m_pageCovers.covers) {
            if (!cover.requested) continue;
            const bool missing = std::ranges::any_of(cover.targets, [](const CoverTarget &t) {
                if (!t.trackTable || t.trackRow < 0) return false;
                const int vr = t.trackTable->visibleRowForSourceIndex(t.trackRow);
                const auto *r = vr >= 0 ? t.trackTable->rowAt(vr) : nullptr;
                return r && r->cover.isNull();
            });
            if (missing) cover.requested = false;
        }

        const auto ratings = lookupRatingsForItems(incoming);
        QVector<CatalogueTrackRow> newRows;
        newRows.reserve(incoming.size());
        for (int i = 0; i < incoming.size(); ++i) {
            newRows.append(buildTrackRow(startIdx + i, incoming.at(i), false, ratings));
        }
        m_likedTrackTable->appendRows(newRows);
        for (int i = 0; i < incoming.size(); ++i) {
            const auto &it = incoming.at(i);
            addCover(it, ExtensionArtwork::Size::Row,
                     {.title = itemTitle(it), .mediaPath = mediaUriForItem(m_extension, it),
                      .trackTable = m_likedTrackTable, .trackRow = startIdx + i},
                     false);
        }
        const qsizetype count = m_items.size();
        setStatus(m_pageStatus, count == 1 ? u"1 result"_s : u"%1 results"_s.arg(count));
        updateLikedFooter();
        return;
    }

    ++m_pageGeneration;
    m_lastPage = page;
    m_lastPresentation = presentation;
    m_pageFailed = false;
    m_hasRenderedPage = true;
    rerenderCurrentPage();
}

void ExtensionCatalogueView::rerenderCurrentPage()
{
    if (!m_hasRenderedPage) return;

    const quint64 keepSerial = m_pageCovers.serial;
    m_pageCovers = {};
    m_pageCovers.serial = keepSerial;
    m_pageSections.clear();
    m_discoveredPageShelves.clear();
    m_pageTrailingSpacer.clear();
    m_pageTrackTables.clear();
    m_likedTrackTable.clear();
    m_likedCountLabel.clear();
    m_likedLoadMoreBtn.clear();
    m_pageListWidgets.clear();
    m_listFocus.clear();
    clearLayout(m_results);

    m_items = m_lastPage.items;
    m_next = m_lastPage.next;

    const bool isBrowse = std::holds_alternative<Browse>(m_pageQuery);
    const QSet<QString> hiddenShelves = isBrowse ? m_hiddenSectionsByPage.value(pagePrefsKey()) : QSet<QString>{};

    // Flatten top-level layout into ordered items to discover titled sections cleanly.
    struct FlatComp {
        Component comp;
    };
    QVector<FlatComp> flat;
    const auto flatten = [&](const auto &self, const QVector<Component> &comps) -> void {
        for (const auto &c : comps) {
            if (c.kind == Component::Kind::Group) {
                self(self, c.children);
            } else {
                flat.append({c});
            }
        }
    };
    if (m_lastPresentation.mode == Presentation::Mode::Layout) {
        flatten(flatten, m_lastPresentation.components);
    }

    // Count sections and determine whether every visible section is vertical (no horizontal grid carousels).
    int totalSections = 0;
    int visibleSections = 0;
    bool anyGridSection = false;
    {
        QString pendingHeading;
        int secIdx = 0;
        for (qsizetype i = 0; i < flat.size(); ++i) {
            const auto &c = flat.at(i).comp;
            if (c.kind == Component::Kind::Heading) {
                pendingHeading = c.text;
            } else if ((c.kind == Component::Kind::List || c.kind == Component::Kind::Grid) && !c.rows.isEmpty()) {
                ++totalSections;
                const QString secKey = normalizeSectionKey(pendingHeading, secIdx++);
                if (!pendingHeading.isEmpty()) {
                    m_discoveredPageShelves.append({secKey, pendingHeading});
                }
                if (!hiddenShelves.contains(secKey)) {
                    ++visibleSections;
                    if (c.kind == Component::Kind::Grid) anyGridSection = true;
                }
                pendingHeading.clear();
            } else {
                pendingHeading.clear();
            }
        }
    }
    if (m_lastPresentation.mode != Presentation::Mode::Layout && !m_items.isEmpty()) {
        totalSections = 1;
        visibleSections = 1;
        anyGridSection = false;
    }

    m_pageSectionCount = std::max(1, visibleSections);
    m_pageVerticalOnly = (visibleSections >= 1 && !anyGridSection);

    const qsizetype count = m_items.size();
    const auto summary = count == 0 ? u"No catalogue results."_s : count == 1
        ? u"1 result"_s : u"%1 results"_s.arg(count);
    setStatus(m_pageStatus, m_lastPresentation.mode == Presentation::Mode::Fallback ? fallbackMessage : summary);

    if (totalSections > 0 && visibleSections == 0) {
        auto *emptyBox = new QWidget;
        auto *emptyLay = new QVBoxLayout(emptyBox);
        emptyLay->setContentsMargins(0, 24, 0, 24);
        emptyLay->setSpacing(10);
        emptyLay->setAlignment(Qt::AlignHCenter);
        auto *msg = makeLabel(u"All shelves on this page are hidden."_s, true, 1.05);
        msg->setAlignment(Qt::AlignCenter);
        emptyLay->addWidget(msg);
        auto *restoreBtn = new QPushButton(u"Customize page shelves…"_s);
        restoreBtn->setCursor(Qt::PointingHandCursor);
        connect(restoreBtn, &QPushButton::clicked, this, &ExtensionCatalogueView::openCustomizeShelvesDialog);
        emptyLay->addWidget(restoreBtn, 0, Qt::AlignHCenter);
        m_results->addWidget(emptyBox, 1);
        return;
    }

    if (m_lastPresentation.mode == Presentation::Mode::Layout) {
        const QSet<QString> foldedSet = isBrowse ? m_foldedSectionsByPage.value(pagePrefsKey()) : QSet<QString>{};
        int secIdx = 0;
        for (qsizetype i = 0; i < flat.size(); ++i) {
            const auto &c = flat.at(i).comp;
            // Detect Heading paired with immediate List/Grid section -> foldable shelf!
            if (c.kind == Component::Kind::Heading && i + 1 < flat.size()) {
                const auto &next = flat.at(i + 1).comp;
                if ((next.kind == Component::Kind::List || next.kind == Component::Kind::Grid) && !next.rows.isEmpty()) {
                    const QString secKey = normalizeSectionKey(c.text, secIdx++);
                    ++i; // consume paired List/Grid
                    if (hiddenShelves.contains(secKey)) continue;

                    const bool isGrid = (next.kind == Component::Kind::Grid);
                    const bool multiFoldable = (visibleSections > 1) || (!c.text.isEmpty() && isBrowse);
                    const bool folded = multiFoldable && foldedSet.contains(secKey);

                    auto *secContainer = new QWidget;
                    auto *secLayout = new QVBoxLayout(secContainer);
                    secLayout->setContentsMargins(0, 2, 0, 4);
                    secLayout->setSpacing(4);

                    QLabel *chevron = nullptr;
                    auto *header = new FoldableSectionHeader(c.text, static_cast<int>(next.rows.size()), folded, chevron, secContainer);
                    header->onToggle = [this, secKey] { toggleSectionFolded(secKey); };
                    header->onContextMenu = [this, secKey, title = c.text](const QPoint &globalPos) {
                        QMenu menu(this);
                        const bool isFolded = m_foldedSectionsByPage.value(pagePrefsKey()).contains(secKey);
                        menu.addAction(isFolded ? u"Expand shelf"_s : u"Collapse shelf"_s, this,
                                       [this, secKey] { toggleSectionFolded(secKey); });
                        if (std::holds_alternative<Browse>(m_pageQuery)) {
                            menu.addAction(u"Hide \"%1\""_s.arg(title), this,
                                           [this, secKey] { hideSection(secKey); });
                            menu.addSeparator();
                            menu.addAction(u"Customize page shelves…"_s, this,
                                           &ExtensionCatalogueView::openCustomizeShelvesDialog);
                        }
                        menu.exec(globalPos);
                    };
                    secLayout->addWidget(header);

                    const bool stretchable = !isGrid || (visibleSections == 1);
                    QWidget *body = buildCollectionWidget(next.rows, isGrid, stretchable);
                    body->setVisible(!folded);
                    secLayout->addWidget(body, stretchable ? 1 : 0);

                    const int initialStretch = (!folded && stretchable) ? 1 : 0;
                    secContainer->setSizePolicy(
                        QSizePolicy::Expanding,
                        initialStretch ? QSizePolicy::Expanding : QSizePolicy::Preferred);
                    m_results->addWidget(secContainer, initialStretch);
                    m_pageSections.append({secKey, c.text, isGrid, folded,
                                           static_cast<int>(next.rows.size()), secContainer, body, chevron});
                    continue;
                }
            }
            if ((c.kind == Component::Kind::List || c.kind == Component::Kind::Grid) && !c.rows.isEmpty()) {
                const QString secKey = normalizeSectionKey({}, secIdx++);
                if (hiddenShelves.contains(secKey)) continue;
                const bool isGrid = (c.kind == Component::Kind::Grid);
                const bool stretchable = !isGrid || (visibleSections == 1);
                QWidget *body = buildCollectionWidget(c.rows, isGrid, stretchable);
                body->setSizePolicy(QSizePolicy::Expanding,
                                    stretchable ? QSizePolicy::Expanding : QSizePolicy::Preferred);
                m_results->addWidget(body, stretchable ? 1 : 0);
                m_pageSections.append({secKey, {}, isGrid, false,
                                       static_cast<int>(c.rows.size()), body, body, nullptr});
                continue;
            }
            // Render other components (Heading without list, Text, Header, Action) normally
            render(m_results, {c});
        }
    } else if (count) {
        QVector<int> rows(count);
        std::iota(rows.begin(), rows.end(), 0);
        QWidget *body = buildCollectionWidget(rows, false, true);
        m_results->addWidget(body, 1);
    }

    auto *spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    m_pageTrailingSpacer = spacer;
    m_results->addWidget(spacer, 1);
    updateVerticalSectionStretches();
    queueCovers();
}

void ExtensionCatalogueView::updateVerticalSectionStretches()
{
    auto naturalTableHeight = [this](const PageSectionEntry &sec) {
        int rowH = m_listRowHeight;
        if (auto *tbl = qobject_cast<CatalogueTrackTable *>(sec.body.data())) {
            rowH = tbl->rowHeightValue();
        } else if (auto *nestedTbl = sec.body->findChild<CatalogueTrackTable *>()) {
            rowH = nestedTbl->rowHeightValue();
        }
        return 28 + sec.rowCount * std::max(18, rowH) + 8;
    };
    auto isCompactMultiSectionList = [this](const PageSectionEntry &sec) {
        return !sec.isGrid && m_pageSectionCount > 1 && sec.rowCount > 0 && sec.rowCount <= 5;
    };

    int stretchingCount = 0;
    for (const auto &sec : m_pageSections) {
        if (!sec.container || !sec.body) continue;
        if (!sec.folded && !isCompactMultiSectionList(sec) && (!sec.isGrid || m_pageSectionCount == 1)) {
            ++stretchingCount;
        }
    }

    for (const auto &sec : m_pageSections) {
        if (!sec.container || !sec.body) continue;
        const int idx = m_results->indexOf(sec.container);
        if (idx < 0) continue;
        const bool expanded = !sec.folded;
        const bool compactList = expanded && isCompactMultiSectionList(sec);
        const bool shouldStretch = expanded && !compactList && (!sec.isGrid || m_pageSectionCount == 1);
        sec.container->setSizePolicy(
            QSizePolicy::Expanding,
            shouldStretch ? QSizePolicy::Expanding : QSizePolicy::Preferred);
        m_results->setStretch(idx, shouldStretch ? 1 : 0);
        if (compactList) {
            const int fitH = std::max(56, naturalTableHeight(sec));
            sec.body->setMinimumHeight(fitH);
            sec.body->setMaximumHeight(fitH);
            sec.body->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        } else if (!sec.isGrid && expanded) {
            int minH = 180;
            if (stretchingCount > 1 && sec.rowCount > 0) {
                minH = std::clamp(naturalTableHeight(sec), 68, 280);
            }
            sec.body->setMinimumHeight(minH);
            sec.body->setMaximumHeight(QWIDGETSIZE_MAX);
            sec.body->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        } else if (sec.isGrid && expanded && m_pageSectionCount == 1) {
            sec.body->setMinimumHeight(gridCardHeight(m_gridCoverSide) + 14);
            sec.body->setMaximumHeight(QWIDGETSIZE_MAX);
            sec.body->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        }
    }

    if (m_pageTrailingSpacer) {
        // Show trailing spacer only when nothing stretches to fill the viewport
        // (for example, multi-carousel grid-only pages or when all foldable sections are collapsed).
        const bool showSpacer = (stretchingCount == 0)
            && !(m_pageSectionCount == 1 && m_pageSections.isEmpty() && !m_items.isEmpty());
        m_pageTrailingSpacer->setVisible(showSpacer);
        const int spIdx = m_results->indexOf(m_pageTrailingSpacer);
        if (spIdx >= 0) m_results->setStretch(spIdx, showSpacer ? 1 : 0);
    }
    m_results->activate();
    if (m_pageScroll && m_pageScroll->widget()) {
        m_pageScroll->widget()->updateGeometry();
    }
    queueCovers();
}

void ExtensionCatalogueView::toggleSectionFolded(const QString &sectionKey)
{
    touchInteraction();
    const QString key = pagePrefsKey();
    auto &foldedSet = m_foldedSectionsByPage[key];
    const bool nowFolded = !foldedSet.contains(sectionKey);
    if (nowFolded) foldedSet.insert(sectionKey);
    else foldedSet.remove(sectionKey);
    if (foldedSet.isEmpty()) m_foldedSectionsByPage.remove(key);
    saveFoldedSections();

    for (auto &sec : m_pageSections) {
        if (sec.key == sectionKey) {
            sec.folded = nowFolded;
            if (sec.body) sec.body->setVisible(!nowFolded);
            if (sec.chevron) sec.chevron->setText(nowFolded ? u"▸"_s : u"▾"_s);
        }
    }
    updateVerticalSectionStretches();
}

void ExtensionCatalogueView::hideSection(const QString &sectionKey)
{
    touchInteraction();
    const QString key = pagePrefsKey();
    m_hiddenSectionsByPage[key].insert(sectionKey);
    saveHiddenSections();
    rerenderCurrentPage();
}

void ExtensionCatalogueView::applyZoomToActiveLists()
{
    for (const auto &listPtr : m_pageListWidgets) {
        if (auto *lw = dynamic_cast<CatalogueListWidget *>(listPtr.data())) {
            lw->applyZoom(m_gridCoverSide, m_listRowHeight);
        }
    }
    for (const auto &listPtr : m_detailListWidgets) {
        if (auto *lw = dynamic_cast<CatalogueListWidget *>(listPtr.data())) {
            lw->applyZoom(m_gridCoverSide, m_listRowHeight);
        }
    }
    updateVerticalSectionStretches();
}

void ExtensionCatalogueView::syncTableSettingsFrom(CatalogueTrackTable *source)
{
    if (!source) return;
    const QString json = source->viewSettingsJson();
    if (json == m_tableSettingsJson) return;
    saveTableSettings(json);
    for (const auto &tbl : m_pageTrackTables) {
        if (tbl && tbl != source) tbl->applyViewSettingsJson(json);
    }
    if (m_detailTable && m_detailTable != source) {
        m_detailTable->applyViewSettingsJson(json);
    }
    for (const auto &tbl : m_detailTrackTables) {
        if (tbl && tbl != source) tbl->applyViewSettingsJson(json);
    }
    updateVerticalSectionStretches();
}

QWidget *ExtensionCatalogueView::buildCollectionWidget(const QVector<int> &rows, bool grid, bool stretchable)
{
    const bool allTracks = !grid && !rows.isEmpty() && std::ranges::all_of(rows, [&](int r) {
        return r >= 0 && r < m_items.size() && isTrackLike(m_items.at(r));
    });
    if (allTracks) {
        return buildTrackTableSection(rows, stretchable);
    }
    return buildListSection(rows, grid, stretchable);
}

QWidget *ExtensionCatalogueView::buildTrackTableSection(const QVector<int> &rows, bool stretchable)
{
    Q_UNUSED(stretchable);
    auto *table = new CatalogueTrackTable;
    table->setObjectName(u"catalogueTrackTable"_s);
    const bool isLiked = (m_destination == u"liked"_s && std::holds_alternative<Browse>(m_pageQuery));
    table->setShowPositionColumn(isLiked);
    table->setShowAlbumColumn(true);
    if (!m_tableSettingsJson.isEmpty()) {
        table->applyViewSettingsJson(m_tableSettingsJson);
    }
    table->setPlayingMediaKey(m_playingMediaKey);

    const auto ratings = lookupRatingsForItems(m_items, rows);
    QVector<CatalogueTrackRow> tableRows;
    tableRows.reserve(rows.size());
    for (const int r : rows) {
        tableRows.append(buildTrackRow(r, m_items.at(r), false, ratings));
    }
    table->setRows(tableRows);
    for (const int r : rows) {
        const auto &item = m_items.at(r);
        addCover(item, ExtensionArtwork::Size::Row,
                 {.title = itemTitle(item), .mediaPath = mediaUriForItem(m_extension, item),
                  .trackTable = table, .trackRow = r}, false);
    }

    table->setMinimumHeight(180);
    table->setMaximumHeight(QWIDGETSIZE_MAX);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    const SelectionSource pageSource = currentSelectionSource(false);
    connect(table, &CatalogueTrackTable::viewSettingsChanged, this, [this, table] {
        touchInteraction();
        syncTableSettingsFrom(table);
    });
    connect(table, &CatalogueTrackTable::rowActivated, this, [this, table, isLiked, pageSource](int tableRow) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        const auto *r = table->rowAt(tableRow);
        if (!r || r->sourceIndex < 0 || r->sourceIndex >= m_items.size()) return;
        if (isLiked) {
            triggerLikedTrackPlay(r->sourceIndex);
        } else {
            triggerQuickPlay(m_items.at(r->sourceIndex), false, r->sourceIndex, u"play_now"_s);
        }
    });
    connect(table, &CatalogueTrackTable::trackRatingChanged, this, [this, pageSource](int sourceIndex, int rating) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        if (sourceIndex < 0 || sourceIndex >= m_items.size()) return;
        emit trackRatingChanged(trackFromCatalogueItem(m_items.at(sourceIndex)), rating);
    });
    connect(table, &CatalogueTrackTable::rowsContextMenuRequested, this,
            [this, table, isLiked, pageSource](const QVector<int> &tableRowsSel, const QPoint &globalPos) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        QVector<IndexedItem> chosen;
        int singleSrc = -1;
        for (const int tr : tableRowsSel) {
            if (const auto *r = table->rowAt(tr); r && r->sourceIndex >= 0 && r->sourceIndex < m_items.size()) {
                chosen.append({r->sourceIndex, m_items.at(r->sourceIndex)});
                if (tableRowsSel.size() == 1) singleSrc = r->sourceIndex;
            }
        }
        if (!chosen.isEmpty()) {
            showItemContextMenu(globalPos, chosen, false, isLiked ? singleSrc : -1);
        }
    });
    connect(table->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        touchInteraction();
        queueCovers(true);
    });

    m_pageTrackTables.append(table);
    watchCovers(table->viewport());

    if (isLiked) {
        m_likedTrackTable = table;
        auto *wrapper = new QWidget;
        wrapper->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        auto *wLayout = new QVBoxLayout(wrapper);
        wLayout->setContentsMargins(0, 0, 0, 0);
        wLayout->setSpacing(4);
        wLayout->addWidget(table, 1);

        auto *footer = new QHBoxLayout;
        footer->setContentsMargins(4, 4, 4, 4);
        m_likedCountLabel = makeLabel({}, false, 0.92);
        m_likedCountLabel->setWordWrap(false);
        m_likedCountLabel->setProperty("catalogueMutedAlpha", 0.68);
        QColor muted = QApplication::palette(this).color(QPalette::WindowText);
        muted.setAlphaF(0.68f);
        m_likedCountLabel->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
        footer->addWidget(m_likedCountLabel);
        footer->addStretch(1);

        m_likedLoadMoreBtn = new QPushButton(u"Load more tracks"_s);
        m_likedLoadMoreBtn->setObjectName(u"catalogueLikedLoadMore"_s);
        m_likedLoadMoreBtn->setCursor(Qt::PointingHandCursor);
        connect(m_likedLoadMoreBtn, &QPushButton::clicked, this, &ExtensionCatalogueView::loadMoreLikedTracks);
        footer->addWidget(m_likedLoadMoreBtn);
        wLayout->addLayout(footer);
        updateLikedFooter();
        return wrapper;
    }

    return table;
}

QWidget *ExtensionCatalogueView::buildListSection(const QVector<int> &rows, bool grid, bool stretchable)
{
    auto *list = new CatalogueListWidget;
    list->setObjectName(u"catalogueResults"_s);
    list->setAccessibleName(u"Catalogue results"_s);
    auto *delegate = new CatalogueCardDelegate(list);
    delegate->gridCoverSide = m_gridCoverSide;
    delegate->listRowHeight = m_listRowHeight;
    list->cardDelegate = delegate;
    list->setItemDelegate(delegate);
    list->setFrameShape(QFrame::NoFrame);
    list->setStyleSheet(QStringLiteral("QListWidget { background: transparent; outline: 0; }"));
    list->setMovement(QListView::Static);
    list->setResizeMode(QListView::Adjust);
    list->setUniformItemSizes(true);
    list->isGridMode = grid;

    const bool multiSection = m_pageSectionCount > 1;
    list->isHorizontalCarousel = grid && multiSection;
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    list->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    if (grid) {
        list->setViewMode(QListView::IconMode);
        list->setFlow(QListView::LeftToRight);
        list->setWrapping(!multiSection);
        const int cw = gridCardWidth(m_gridCoverSide);
        const int ch = gridCardHeight(m_gridCoverSide);
        list->setGridSize(QSize(cw + 8, ch + 8));
        list->setSpacing(4);
        list->setIconSize(QSize(m_gridCoverSide, m_gridCoverSide));
        if (multiSection) {
            list->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            OverlayScrollBar::install(list, Qt::Horizontal);
            SmoothScroller::install(list, Qt::Horizontal);
        } else {
            list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            OverlayScrollBar::install(list, Qt::Vertical);
            SmoothScroller::install(list, Qt::Vertical);
        }
    } else {
        list->setViewMode(QListView::ListMode);
        list->setSpacing(0);
        const int thumb = std::clamp(m_listRowHeight - 6, 14, 48);
        list->setIconSize(QSize(thumb, thumb));
        list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        OverlayScrollBar::install(list, Qt::Vertical);
        SmoothScroller::install(list, Qt::Vertical);
    }

    const bool canPlayCollection = hasCatalogueAction(u"play-collection"_s);
    for (const auto row : rows) {
        const auto &item = m_items.at(row);
        const auto title = itemTitle(item);
        const auto artist = credits(item);
        const auto version = fact(item.fields.version);
        QStringList subParts;
        if (!artist.isEmpty()) subParts.append(artist);
        else subParts.append(kindLabel(item.kind));
        if (!version.isEmpty()) subParts.append(version);
        const QString subtitle = subParts.join(u" · "_s);
        const QString duration = formatDuration(item);
        const bool playable = isPlayableTrack(item) || (canPlayCollection && isPlayableCollection(item));

        auto *entry = new QListWidgetItem(title, list);
        entry->setData(RoleRowIndex, row);
        entry->setData(RoleTitle, title);
        entry->setData(RoleSubtitle, subtitle);
        entry->setData(RoleDuration, duration);
        entry->setData(RolePlayable, playable);
        entry->setData(RoleGridMode, grid);

        const auto artSize = grid ? ExtensionArtwork::Size::Detail : ExtensionArtwork::Size::Row;
        addCover(item, artSize,
                 {.title = title, .mediaPath = mediaUriForItem(m_extension, item),
                  .list = list, .row = entry}, false);
    }

    if (grid) {
        if (multiSection) {
            list->setFixedHeight(gridCardHeight(m_gridCoverSide) + 14);
        } else {
            list->setMinimumHeight(gridCardHeight(m_gridCoverSide) + 14);
            list->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        }
    } else {
        Q_UNUSED(stretchable);
        list->setMinimumHeight(140);
        list->setMaximumHeight(QWIDGETSIZE_MAX);
        list->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }

    const SelectionSource pageSource = currentSelectionSource(false);
    list->onInteraction = [this] { touchInteraction(); };
    list->onQuickPlay = [this, pageSource](int row) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        if (row >= 0 && row < m_items.size()) triggerQuickPlay(m_items.at(row), false, row);
    };
    list->onContextMenu = [this, pageSource](int row, const QPoint &globalPos) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        if (row >= 0 && row < m_items.size()) showItemContextMenu(globalPos, {{row, m_items.at(row)}}, false);
    };
    list->onZoomDelta = [this, grid](int stepDir) {
        touchInteraction();
        if (grid) {
            const int next = std::clamp(m_gridCoverSide + stepDir * kGridCoverStep, kMinGridCoverSide, kMaxGridCoverSide);
            if (next == m_gridCoverSide) return;
            m_gridCoverSide = next;
        } else {
            const int next = std::clamp(m_listRowHeight + stepDir * kListRowStep, kMinListRowH, kMaxListRowH);
            if (next == m_listRowHeight) return;
            m_listRowHeight = next;
        }
        saveZoomSettings();
        applyZoomToActiveLists();
    };

    list->setCurrentRow(0);
    m_pageListWidgets.append(list);
    watchCovers(list->viewport());
    connect(list->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        touchInteraction();
        queueCovers(true);
    });
    connect(list->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        touchInteraction();
        queueCovers(true);
    });
    connect(list, &QListWidget::itemActivated, this, [this, pageSource](QListWidgetItem *entry) {
        touchInteraction();
        if (!isCurrentSelectionSource(pageSource, true)) return;
        const int idx = entry->data(RoleRowIndex).toInt();
        if (idx < 0 || idx >= m_items.size()) return;
        requestDetail(m_items.at(idx));
    });
    return list;
}

void ExtensionCatalogueView::displayDetail(quint64 serial, const Item &item, const Presentation &presentation,
                                           const QVector<Item> &detailItems, Cursor detailNext,
                                           std::optional<int> detailTotalCount, bool detailDynamic, bool appendChunk)
{
    m_detailNext = detailNext;
    if (detailTotalCount) m_detailTotalCount = detailTotalCount;
    if (detailDynamic) m_detailDynamic = true;

    if (appendChunk && m_detailTable) {
        m_detailCovers.serial = serial;
        for (auto &cover : m_detailCovers.covers) {
            if (!cover.requested) continue;
            const bool missingIcon = std::ranges::any_of(cover.targets, [](const CoverTarget &t) {
                if (!t.trackTable || t.trackRow < 0) return false;
                const int vr = t.trackTable->visibleRowForSourceIndex(t.trackRow);
                const auto *r = vr >= 0 ? t.trackTable->rowAt(vr) : nullptr;
                return r && r->cover.isNull();
            });
            if (missingIcon) cover.requested = false;
        }
        appendDetailTrackRows(detailItems);
        updateDetailFooter();
        return;
    }

    clearDetail();
    m_detailCovers.serial = serial;
    m_detailRoot = item;
    m_detailNext = detailNext;
    m_detailTotalCount = detailTotalCount;
    m_detailDynamic = detailDynamic;

    setStatus(m_detailStatus, presentation.mode == Presentation::Mode::Fallback ? fallbackMessage : QString());

    // Partition detail presentation components into hero actions, metadata subtitles/bio,
    // multi-shelf artist sections, and remaining body blocks (such as lyrics).
    QVector<Component> heroActions;
    QVector<Component> flatNonActions;
    if (presentation.mode == Presentation::Mode::Layout) {
        const auto split = [&](const auto &self, const QVector<Component> &comps) -> void {
            for (const auto &c : comps) {
                if (c.kind == Component::Kind::Action) {
                    heroActions.append(c);
                } else if (c.kind == Component::Kind::Group) {
                    const bool onlyActions = !c.children.isEmpty()
                        && std::ranges::all_of(c.children, [](const Component &ch) {
                               return ch.kind == Component::Kind::Action;
                           });
                    if (onlyActions) {
                        for (const auto &ch : c.children) heroActions.append(ch);
                    } else {
                        self(self, c.children);
                    }
                } else {
                    flatNonActions.append(c);
                }
            }
        };
        split(split, presentation.components);
    }

    const bool hasDetailShelves = !detailItems.isEmpty()
        && std::ranges::any_of(flatNonActions, [](const Component &c) {
               return c.kind == Component::Kind::List || c.kind == Component::Kind::Grid;
           });

    QStringList heroSubtitles;
    QStringList heroBios;
    QVector<Component> shelfComponents;
    QVector<Component> extraBodyComponents;
    bool seenShelf = false;
    const QString rootTitle = itemTitle(item);
    for (const auto &c : flatNonActions) {
        if (c.kind == Component::Kind::Header) {
            if (c.text == rootTitle) {
                if (!c.subtitle.isEmpty()) heroSubtitles.append(c.subtitle);
            } else {
                extraBodyComponents.append(c);
            }
        } else if (hasDetailShelves) {
            if (c.kind == Component::Kind::Text && !seenShelf && item.kind == SubjectKind::Artist) {
                if (!c.text.trimmed().isEmpty()) heroBios.append(c.text.trimmed());
            } else if (c.kind == Component::Kind::Heading
                       || c.kind == Component::Kind::List
                       || c.kind == Component::Kind::Grid) {
                if (c.kind == Component::Kind::List || c.kind == Component::Kind::Grid) seenShelf = true;
                shelfComponents.append(c);
            } else {
                extraBodyComponents.append(c);
            }
        } else {
            extraBodyComponents.append(c);
        }
    }

    // Architectural Hero Header
    auto *heroFrame = new QFrame;
    auto *heroLayout = new QHBoxLayout(heroFrame);
    heroLayout->setContentsMargins(0, 0, 0, 10);
    heroLayout->setSpacing(18);
    heroLayout->setAlignment(Qt::AlignTop);

    coverLabel(heroLayout, item, ExtensionArtwork::Size::Detail, true);

    auto *metaCol = new QVBoxLayout;
    metaCol->setContentsMargins(0, 2, 0, 0);
    metaCol->setSpacing(5);

    QStringList metaBits{kindLabel(item.kind)};
    if (const auto version = fact(item.fields.version); !version.isEmpty()) metaBits.append(version);
    for (const auto &sub : heroSubtitles) {
        if (!metaBits.contains(sub)) metaBits.append(sub);
    }
    if (!hasDetailShelves) {
        if (m_detailTotalCount && *m_detailTotalCount > 0) {
            metaBits.append(*m_detailTotalCount == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(*m_detailTotalCount));
        } else if (!detailItems.isEmpty()) {
            if (!m_detailNext.isNull()) metaBits.append(u"%1+ tracks"_s.arg(detailItems.size()));
            else metaBits.append(detailItems.size() == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(detailItems.size()));
        }
    }
    if (const auto dur = formatDuration(item); !dur.isEmpty()) metaBits.append(dur);

    auto *typeMeta = makeMutedDotLabel(metaBits.join(u" · "_s), 0.92, 0.68);
    m_detailHeroMeta = typeMeta;
    QColor muted = QApplication::palette(this).color(QPalette::WindowText);
    muted.setAlphaF(0.68f);
    metaCol->addWidget(typeMeta);

    QString displayTitle = rootTitle;
    if ((displayTitle == u"Playlist"_s || displayTitle == u"Album"_s || displayTitle == u"Title unavailable"_s)
        && !m_requestedDetailTitle.isEmpty()) {
        displayTitle = m_requestedDetailTitle;
    }
    auto *titleLbl = makeLabel(displayTitle, true, 1.50);
    metaCol->addWidget(titleLbl);

    if (const auto artist = credits(item); !artist.isEmpty()) {
        auto *artistLbl = makeLabel(artist, false, 1.04);
        metaCol->addWidget(artistLbl);
    }
    if (const auto released = trackdisplay::isoDate(fact(item.fields.released)); !released.isEmpty()) {
        auto *relLbl = makeLabel(u"Released: %1"_s.arg(released), false, 0.92);
        relLbl->setProperty("catalogueMutedAlpha", 0.68);
        relLbl->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
        metaCol->addWidget(relLbl);
    }
    if (!heroBios.isEmpty()) {
        const QString fullBio = heroBios.join(u" "_s);
        QString shortBio = fullBio;
        if (shortBio.size() > 240) {
            shortBio = shortBio.left(237).trimmed() + u"…"_s;
        }
        auto *bioLbl = makeLabel(shortBio, false, 0.90);
        bioLbl->setMaximumWidth(680);
        bioLbl->setToolTip(fullBio);
        bioLbl->setProperty("catalogueMutedAlpha", 0.68);
        bioLbl->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
        metaCol->addWidget(bioLbl);
    }

    auto *actionRow = new QHBoxLayout;
    actionRow->setContentsMargins(0, 6, 0, 0);
    actionRow->setSpacing(8);

    const bool hasPlayableDetailTracks = std::ranges::any_of(detailItems, isPlayableTrack);

    auto *overflowBtn = new QToolButton;
    overflowBtn->setObjectName(u"catalogueDetailOverflow"_s);
    overflowBtn->setText(u"⋯"_s);
    overflowBtn->setToolTip(u"More actions"_s);
    overflowBtn->setAccessibleName(u"More actions"_s);
    overflowBtn->setPopupMode(QToolButton::InstantPopup);
    overflowBtn->setCursor(Qt::PointingHandCursor);
    overflowBtn->setProperty("catalogueOutlineButton", true);
    {
        const QPalette pal = QApplication::palette(this);
        const QColor borderCol = m_separatorColor.isValid() ? m_separatorColor : pal.color(QPalette::Mid);
        QColor hoverBg = pal.color(QPalette::WindowText);
        hoverBg.setAlphaF(0.08f);
        overflowBtn->setStyleSheet(QStringLiteral(
            "QToolButton { border: 1px solid %1; border-radius: 5px; padding: 5px 11px; font-weight: 600; }"
            "QToolButton:hover { background: %2; }"
            "QToolButton::menu-indicator { image: none; width: 0px; }")
            .arg(borderCol.name(QColor::HexRgb), hoverBg.name(QColor::HexArgb)));
    }
    auto *overflowMenu = new QMenu(overflowBtn);
    overflowBtn->setMenu(overflowMenu);
    const SelectionSource detailSource = currentSelectionSource(true);

    if (!heroActions.isEmpty()) {
        const auto &firstAct = heroActions.at(0);
        const bool canInstantPlayLoaded = !detailItems.isEmpty() && !hasDetailShelves && hasPlayableDetailTracks
            && firstAct.action == Component::Action::Invoke && firstAct.target == u"play-collection"_s;
        if (canInstantPlayLoaded) {
            QString label = firstAct.text.isEmpty() ? u"Play now"_s : firstAct.text;
            auto *playBtn = new QPushButton(label.replace(u'&', u"&&"_s));
            playBtn->setCursor(Qt::PointingHandCursor);
            playBtn->setProperty("cataloguePrimaryButton", true);
            const QPalette pal = QApplication::palette(this);
            playBtn->setStyleSheet(QStringLiteral(
                "QPushButton { background: %1; color: %2; border: none; border-radius: 5px; padding: 6px 18px; font-weight: 600; }")
                .arg(pal.color(QPalette::Highlight).name(QColor::HexRgb),
                     pal.color(QPalette::HighlightedText).name(QColor::HexRgb)));
            connect(playBtn, &QPushButton::clicked, this, [this, item, detailSource] {
                touchInteraction();
                if (!isCurrentSelectionSource(detailSource, true)) {
                    emitStaleDirectAction(detailSource, {{std::nullopt, item}}, u"play-collection"_s, itemTitle(item));
                    return;
                }
                for (int i = 0; i < m_detailItems.size(); ++i) {
                    if (isPlayableTrack(m_detailItems.at(i))) {
                        triggerDetailTrackPlay(i, detailSource, {}, true);
                        return;
                    }
                }
                triggerQuickPlay(item, true, std::nullopt, u"play-collection"_s, detailSource, true);
            });
            actionRow->addWidget(playBtn);
        } else {
            action(actionRow, firstAct, &item, true);
        }
        for (qsizetype i = 1; i < heroActions.size(); ++i) {
            addComponentActionToMenu(overflowMenu, heroActions.at(i), &item);
        }
    } else if (isPlayableTrack(item)) {
        auto *playBtn = new QPushButton(u"Play now"_s);
        playBtn->setCursor(Qt::PointingHandCursor);
        playBtn->setProperty("cataloguePrimaryButton", true);
        const QPalette pal = QApplication::palette(this);
        playBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 5px; padding: 6px 18px; font-weight: 600; }")
            .arg(pal.color(QPalette::Highlight).name(QColor::HexRgb),
                 pal.color(QPalette::HighlightedText).name(QColor::HexRgb)));
        connect(playBtn, &QPushButton::clicked, this, [this, item, detailSource] {
            triggerQuickPlay(item, true, std::nullopt, u"play_now"_s, detailSource, true);
        });
        actionRow->addWidget(playBtn);

        overflowMenu->addAction(u"Play next"_s, this, [this, item, detailSource] {
            triggerQuickPlay(item, true, std::nullopt, u"play_next"_s, detailSource, true);
        });
        overflowMenu->addAction(u"Add to queue"_s, this, [this, item, detailSource] {
            triggerQuickPlay(item, true, std::nullopt, u"enqueue"_s, detailSource, true);
        });
        if (hasCatalogueAction(u"start-radio"_s)) {
            overflowMenu->addSeparator();
            overflowMenu->addAction(u"Start song radio"_s, this, [this, item, detailSource] {
                if (!isCurrentSelectionSource(detailSource, true)) return;
                emit startExtensionRadioRequested(m_extension, trackFromCatalogueItem(item));
            });
        }
    } else if (isPlayableCollection(item) && (hasPlayableDetailTracks || hasCatalogueAction(u"play-collection"_s))) {
        auto *playBtn = new QPushButton(u"Play now"_s);
        playBtn->setCursor(Qt::PointingHandCursor);
        playBtn->setProperty("cataloguePrimaryButton", true);
        const QPalette pal = QApplication::palette(this);
        playBtn->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 5px; padding: 6px 18px; font-weight: 600; }")
            .arg(pal.color(QPalette::Highlight).name(QColor::HexRgb),
                 pal.color(QPalette::HighlightedText).name(QColor::HexRgb)));
        connect(playBtn, &QPushButton::clicked, this, [this, item, detailSource] {
            if (!isCurrentSelectionSource(detailSource, true)) {
                emitStaleDirectAction(detailSource, {{std::nullopt, item}}, u"play-collection"_s, itemTitle(item));
                return;
            }
            for (int i = 0; i < m_detailItems.size(); ++i) {
                if (isPlayableTrack(m_detailItems.at(i))) {
                    triggerDetailTrackPlay(i, detailSource, {}, true);
                    return;
                }
            }
            triggerQuickPlay(item, true, std::nullopt, u"play-collection"_s, detailSource, true);
        });
        actionRow->addWidget(playBtn);

        if (hasCatalogueAction(u"play-collection-next"_s)) {
            overflowMenu->addAction(u"Play next"_s, this, [this, item, detailSource] {
                triggerQuickPlay(item, true, std::nullopt, u"play-collection-next"_s, detailSource, true);
            });
        }
        if (hasCatalogueAction(u"enqueue-collection"_s)) {
            overflowMenu->addAction(u"Add to queue"_s, this, [this, item, detailSource] {
                triggerQuickPlay(item, true, std::nullopt, u"enqueue-collection"_s, detailSource, true);
            });
        }
        if (hasCatalogueAction(u"start-radio"_s)) {
            if (!overflowMenu->isEmpty()) overflowMenu->addSeparator();
            overflowMenu->addAction(u"Start radio"_s, this, [this, item, detailSource] {
                triggerQuickPlay(item, true, std::nullopt, u"start-radio"_s, detailSource, true);
            });
        }
    }

    appendGoToNavigationActions(overflowMenu, item, true);

    if (isPlayableTrack(item)) {
        if (!overflowMenu->isEmpty()) overflowMenu->addSeparator();
        emit personalMenuRequested(*overflowMenu, trackFromCatalogueItem(item));
    }

    if (!overflowMenu->isEmpty()) overflowMenu->addSeparator();
    overflowMenu->addAction(u"Refresh"_s, this, [this, ref = item.source.ref, kind = item.kind, displayTitle] {
        requestDetailRef(ref, kind, displayTitle, false);
    });

    actionRow->addWidget(overflowBtn);
    actionRow->addStretch(1);
    metaCol->addLayout(actionRow);
    metaCol->addStretch(1);
    heroLayout->addLayout(metaCol, 1);

    auto *divider = new QFrame;
    divider->setFrameShape(QFrame::HLine);
    divider->setFrameShadow(QFrame::Plain);
    divider->setProperty("catalogueDivider", true);
    divider->setStyleSheet(QStringLiteral("color: %1;").arg(
        (m_separatorColor.isValid() ? m_separatorColor : QApplication::palette(this).color(QPalette::Mid)).name(QColor::HexRgb)));

    if (!detailItems.isEmpty() && !hasDetailShelves) {
        auto *heroBundle = new QWidget;
        auto *bundleLayout = new QVBoxLayout(heroBundle);
        bundleLayout->setContentsMargins(0, 0, 0, 0);
        bundleLayout->setSpacing(6);
        bundleLayout->addWidget(heroFrame);
        bundleLayout->addWidget(divider);

        auto *clip = new DetailHeroClip(heroBundle);
        clip->installEventFilter(this);
        m_detailHeroClip = clip;
        m_detailResults->addWidget(clip, 0);

        buildDetailTrackSection(detailItems);

        if (!extraBodyComponents.isEmpty()) {
            render(m_detailResults, extraBodyComponents, &item);
        }
    } else if (hasDetailShelves) {
        m_detailResults->addWidget(heroFrame);
        m_detailResults->addWidget(divider);
        m_detailItems = detailItems;

        QString pendingHeading;
        for (const auto &c : shelfComponents) {
            if (c.kind == Component::Kind::Heading) {
                pendingHeading = c.text;
            } else if (c.kind == Component::Kind::List || c.kind == Component::Kind::Grid) {
                QVector<int> validRows;
                validRows.reserve(c.rows.size());
                for (const int row : c.rows) {
                    if (row >= 0 && row < m_detailItems.size()) validRows.append(row);
                }
                if (validRows.isEmpty()) {
                    pendingHeading.clear();
                    continue;
                }
                if (!pendingHeading.isEmpty()) {
                    auto *hdr = makeLabel(pendingHeading, true, 1.12);
                    hdr->setContentsMargins(0, 8, 0, 2);
                    m_detailResults->addWidget(hdr);
                    pendingHeading.clear();
                }
                const bool allTracks = std::ranges::all_of(validRows, [this](int r) {
                    return isPlayableTrack(m_detailItems.at(r));
                });
                if (c.kind == Component::Kind::List && allTracks) {
                    m_detailResults->addWidget(buildDetailShelfTrackTable(validRows));
                } else {
                    m_detailResults->addWidget(buildDetailShelfCarousel(validRows));
                }
            }
        }
        if (!extraBodyComponents.isEmpty()) {
            render(m_detailResults, extraBodyComponents, &item);
        }
        m_detailResults->addStretch(1);
    } else {
        m_detailResults->addWidget(heroFrame);
        m_detailResults->addWidget(divider);
        if (!extraBodyComponents.isEmpty()) {
            render(m_detailResults, extraBodyComponents, &item);
        }
        m_detailResults->addStretch(1);
    }
}

QWidget *ExtensionCatalogueView::buildDetailShelfTrackTable(const QVector<int> &rows)
{
    auto *table = new CatalogueTrackTable;
    table->setObjectName(u"catalogueDetailShelfTracks"_s);
    table->setAccessibleName(u"Songs"_s);
    table->setShowPositionColumn(true);
    table->setShowAlbumColumn(true);
    if (!m_tableSettingsJson.isEmpty()) {
        table->applyViewSettingsJson(m_tableSettingsJson);
    }
    table->setPlayingMediaKey(m_playingMediaKey);

    const auto ratings = lookupRatingsForItems(m_detailItems, rows);
    QVector<CatalogueTrackRow> trackRows;
    trackRows.reserve(rows.size());
    for (int i = 0; i < rows.size(); ++i) {
        const int srcIdx = rows.at(i);
        CatalogueTrackRow rowData = buildTrackRow(srcIdx, m_detailItems.at(srcIdx), false, ratings);
        rowData.displayPosition = i + 1;
        trackRows.append(std::move(rowData));
    }
    table->setRows(trackRows);

    for (const int srcIdx : rows) {
        const auto &item = m_detailItems.at(srcIdx);
        addCover(item, ExtensionArtwork::Size::Row,
                 {.title = itemTitle(item), .mediaPath = mediaUriForItem(m_extension, item),
                  .trackTable = table, .trackRow = srcIdx}, true);
    }

    const int headerH = table->horizontalHeader()->height() > 0 ? table->horizontalHeader()->height() : 30;
    const int rowH = table->verticalHeader()->defaultSectionSize() > 0 ? table->verticalHeader()->defaultSectionSize() : 34;
    const int visibleRows = std::clamp(static_cast<int>(rows.size()), 1, 10);
    table->setFixedHeight(headerH + visibleRows * rowH + 6);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    const SelectionSource detailSource = currentSelectionSource(true);
    connect(table, &CatalogueTrackTable::viewSettingsChanged, this, [this, table] {
        touchInteraction();
        syncTableSettingsFrom(table);
    });
    connect(table, &CatalogueTrackTable::rowActivated, this, [this, table, detailSource](int visibleRow) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (const auto *r = table->rowAt(visibleRow)) {
            triggerDetailTrackPlay(r->sourceIndex);
        }
    });
    connect(table, &CatalogueTrackTable::trackRatingChanged, this, [this, detailSource](int sourceIndex, int rating) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (sourceIndex < 0 || sourceIndex >= m_detailItems.size()) return;
        emit trackRatingChanged(trackFromCatalogueItem(m_detailItems.at(sourceIndex)), rating);
    });
    connect(table, &CatalogueTrackTable::rowsContextMenuRequested, this,
            [this, table, detailSource](const QVector<int> &visRows, const QPoint &globalPos) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        QVector<IndexedItem> chosen;
        int singleRow = -1;
        for (const int vr : visRows) {
            if (const auto *r = table->rowAt(vr); r && r->sourceIndex >= 0 && r->sourceIndex < m_detailItems.size()) {
                chosen.append({r->sourceIndex, m_detailItems.at(r->sourceIndex)});
                if (visRows.size() == 1) singleRow = r->sourceIndex;
            }
        }
        if (!chosen.isEmpty()) {
            showItemContextMenu(globalPos, chosen, true, singleRow);
        }
    });
    connect(table->verticalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        touchInteraction();
        queueCovers(true);
    });

    m_detailTrackTables.append(table);
    watchCovers(table->viewport());
    return table;
}

QWidget *ExtensionCatalogueView::buildDetailShelfCarousel(const QVector<int> &rows)
{
    auto *list = new CatalogueListWidget;
    list->setObjectName(u"catalogueDetailShelfGrid"_s);
    list->setAccessibleName(u"Catalogue shelf"_s);
    list->setUniformItemSizes(true);
    list->setWordWrap(false);
    list->setSelectionMode(QAbstractItemView::SingleSelection);
    list->setFrameShape(QFrame::NoFrame);
    list->isGridMode = true;
    list->isHorizontalCarousel = true;

    auto *delegate = new CatalogueCardDelegate(list);
    delegate->gridCoverSide = m_gridCoverSide;
    list->cardDelegate = delegate;
    list->setItemDelegate(delegate);

    list->setViewMode(QListView::IconMode);
    list->setFlow(QListView::LeftToRight);
    list->setWrapping(false);
    list->setResizeMode(QListView::Adjust);
    list->setMovement(QListView::Static);
    list->setSpacing(10);
    list->setGridSize(QSize(gridCardWidth(m_gridCoverSide), gridCardHeight(m_gridCoverSide)));
    list->setIconSize(QSize(m_gridCoverSide, m_gridCoverSide));
    list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    list->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    list->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    OverlayScrollBar::install(list, Qt::Horizontal);
    SmoothScroller::install(list, Qt::Horizontal);

    const bool canPlayCollection = hasCatalogueAction(u"play-collection"_s);
    for (const int row : rows) {
        const auto &item = m_detailItems.at(row);
        const auto title = itemTitle(item);
        const auto artist = credits(item);
        const auto version = fact(item.fields.version);
        const auto released = trackdisplay::isoDate(fact(item.fields.released));
        QStringList subParts;
        if (!artist.isEmpty()) subParts.append(artist);
        else subParts.append(kindLabel(item.kind));
        if (!released.isEmpty()) subParts.append(released);
        else if (!version.isEmpty()) subParts.append(version);
        const QString subtitle = subParts.join(u" · "_s);
        const bool playable = isPlayableTrack(item) || (canPlayCollection && isPlayableCollection(item));

        auto *entry = new QListWidgetItem(title, list);
        entry->setData(RoleRowIndex, row);
        entry->setData(RoleTitle, title);
        entry->setData(RoleSubtitle, subtitle);
        entry->setData(RoleDuration, formatDuration(item));
        entry->setData(RolePlayable, playable);
        entry->setData(RoleGridMode, true);

        addCover(item, ExtensionArtwork::Size::Detail,
                 {.title = title, .mediaPath = mediaUriForItem(m_extension, item),
                  .list = list, .row = entry}, true);
    }

    const SelectionSource detailSource = currentSelectionSource(true);
    list->setFixedHeight(gridCardHeight(m_gridCoverSide) + 14);
    list->onInteraction = [this] { touchInteraction(); };
    list->onQuickPlay = [this, detailSource](int row) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (row >= 0 && row < m_detailItems.size()) triggerQuickPlay(m_detailItems.at(row), true, row);
    };
    list->onContextMenu = [this, detailSource](int row, const QPoint &globalPos) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (row >= 0 && row < m_detailItems.size()) showItemContextMenu(globalPos, {{row, m_detailItems.at(row)}}, true);
    };
    list->onZoomDelta = [this](int stepDir) {
        touchInteraction();
        const int next = std::clamp(m_gridCoverSide + stepDir * kGridCoverStep, kMinGridCoverSide, kMaxGridCoverSide);
        if (next == m_gridCoverSide) return;
        m_gridCoverSide = next;
        saveZoomSettings();
        applyZoomToActiveLists();
    };

    m_detailListWidgets.append(list);
    watchCovers(list->viewport());
    connect(list->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this] {
        touchInteraction();
        queueCovers(true);
    });
    connect(list, &QListWidget::itemActivated, this, [this, detailSource](QListWidgetItem *entry) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        const int idx = entry->data(RoleRowIndex).toInt();
        if (idx < 0 || idx >= m_detailItems.size()) return;
        requestDetail(m_detailItems.at(idx));
    });
    return list;
}

void ExtensionCatalogueView::buildDetailTrackSection(const QVector<Item> &initialItems)
{
    auto *table = new CatalogueTrackTable;
    table->setObjectName(u"catalogueDetailTracks"_s);
    table->setAccessibleName(u"Track list"_s);
    table->setShowPositionColumn(true);
    const bool isAlbumDetail = m_detailRoot
        && (m_detailRoot->kind == SubjectKind::Release || m_detailRoot->kind == SubjectKind::ReleaseGroup);
    table->setShowAlbumColumn(!isAlbumDetail);
    if (!m_tableSettingsJson.isEmpty()) {
        table->applyViewSettingsJson(m_tableSettingsJson);
    }
    table->setPlayingMediaKey(m_playingMediaKey);
    table->setMinimumHeight(200);
    table->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    const SelectionSource detailSource = currentSelectionSource(true);
    connect(table, &CatalogueTrackTable::viewSettingsChanged, this, [this, table] {
        touchInteraction();
        syncTableSettingsFrom(table);
    });
    connect(table, &CatalogueTrackTable::rowActivated, this, [this, table, detailSource](int visibleRow) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (const auto *r = table->rowAt(visibleRow)) {
            triggerDetailTrackPlay(r->sourceIndex);
        }
    });
    connect(table, &CatalogueTrackTable::trackRatingChanged, this, [this, detailSource](int sourceIndex, int rating) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        if (sourceIndex < 0 || sourceIndex >= m_detailItems.size()) return;
        emit trackRatingChanged(trackFromCatalogueItem(m_detailItems.at(sourceIndex)), rating);
    });
    connect(table, &CatalogueTrackTable::rowsContextMenuRequested, this,
            [this, table, detailSource](const QVector<int> &rows, const QPoint &globalPos) {
        touchInteraction();
        if (!isCurrentSelectionSource(detailSource, true)) return;
        QVector<IndexedItem> chosen;
        int singleRow = -1;
        for (const int visibleRow : rows) {
            if (const auto *r = table->rowAt(visibleRow); r && r->sourceIndex >= 0 && r->sourceIndex < m_detailItems.size()) {
                chosen.append({r->sourceIndex, m_detailItems.at(r->sourceIndex)});
                if (rows.size() == 1) singleRow = r->sourceIndex;
            }
        }
        if (!chosen.isEmpty()) {
            showItemContextMenu(globalPos, chosen, true, singleRow);
        }
    });
    table->setSmoothScrollingEnabled(false);

    connect(table, &CatalogueTrackTable::nearBottomReached, this, [this] {
        if (shouldAutoPaginateDetail()) {
            loadMoreDetailTracks();
        }
    });
    connect(table->verticalScrollBar(), &QScrollBar::rangeChanged, this, [this](int, int) {
        updateDetailFooter();
    });
    connect(table->verticalScrollBar(), &QScrollBar::valueChanged, this, [this](int value) {
        touchInteraction();
        const bool fromDriver = m_detailUnifiedScroller && m_detailUnifiedScroller->isApplyingStep();
        if (!fromDriver) {
            if (m_detailUnifiedScroller) m_detailUnifiedScroller->cancel();
            if (value > 0 && m_detailHeroClip) {
                if (auto *clip = static_cast<DetailHeroClip *>(m_detailHeroClip.data());
                    clip->scrollOffset() < clip->fullHeight()) {
                    clip->setScrollOffset(clip->fullHeight());
                }
            }
        }
        queueCovers(true);
    });

    SmoothScrollDriver::Hooks hooks;
    hooks.range = [this]() -> std::pair<int, int> {
        if (!m_detailTable) return {0, 0};
        const auto *vbar = m_detailTable->verticalScrollBar();
        const int vMax = vbar ? vbar->maximum() : 0;
        const int curOff = m_detailHeroClip
            ? static_cast<DetailHeroClip *>(m_detailHeroClip.data())->scrollOffset()
            : 0;
        return {0, std::max(0, vMax + curOff)};
    };
    hooks.value = [this]() -> int {
        if (!m_detailTable) return 0;
        const auto *vbar = m_detailTable->verticalScrollBar();
        const int curOff = m_detailHeroClip
            ? static_cast<DetailHeroClip *>(m_detailHeroClip.data())->scrollOffset()
            : 0;
        return curOff + (vbar ? vbar->value() : 0);
    };
    hooks.setValue = [this](int virtualPos) {
        if (!m_detailTable) return;
        auto *vbar = m_detailTable->verticalScrollBar();
        if (m_detailHeroClip) {
            auto *clip = static_cast<DetailHeroClip *>(m_detailHeroClip.data());
            const int fullH = clip->fullHeight();
            const int clipOff = std::clamp(virtualPos, 0, fullH);
            const int tblVal = std::max(0, virtualPos - fullH);
            clip->setScrollOffset(clipOff);
            if (vbar) {
                vbar->setValue(std::clamp(tblVal, vbar->minimum(), vbar->maximum()));
            }
        } else if (vbar) {
            vbar->setValue(std::clamp(virtualPos, vbar->minimum(), vbar->maximum()));
        }
        queueCovers(true);
    };
    hooks.notchPixels = []() -> int {
        return SmoothScrollDriver::defaultWheelStepPixels();
    };
    m_detailUnifiedScroller = new SmoothScrollDriver(std::move(hooks), table);

    m_detailTable = table;
    m_detailResults->addWidget(table, 1);
    watchCovers(table->viewport());

    auto *footerWidget = new QWidget;
    footerWidget->setObjectName(u"catalogueDetailFooter"_s);
    auto *footer = new QHBoxLayout(footerWidget);
    footer->setContentsMargins(4, 4, 4, 4);
    m_detailCountLabel = makeLabel({}, false, 0.92);
    m_detailCountLabel->setWordWrap(false);
    m_detailCountLabel->setProperty("catalogueMutedAlpha", 0.68);
    QColor muted = QApplication::palette(this).color(QPalette::WindowText);
    muted.setAlphaF(0.68f);
    m_detailCountLabel->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    footer->addWidget(m_detailCountLabel);
    footer->addStretch(1);

    m_detailLoadMoreBtn = new QPushButton(u"Load more tracks"_s);
    m_detailLoadMoreBtn->setObjectName(u"catalogueDetailLoadMore"_s);
    m_detailLoadMoreBtn->setCursor(Qt::PointingHandCursor);
    connect(m_detailLoadMoreBtn, &QPushButton::clicked, this, &ExtensionCatalogueView::loadMoreDetailTracks);
    footer->addWidget(m_detailLoadMoreBtn);
    m_detailFooterWidget = footerWidget;
    m_detailResults->addWidget(footerWidget, 0);

    appendDetailTrackRows(initialItems);
    updateDetailFooter();
}

bool ExtensionCatalogueView::shouldAutoPaginateDetail() const
{
    if (m_detailDynamic || m_detailNext.isNull() || m_detailLoadFailed) {
        return false;
    }
    if (!m_detailTotalCount || *m_detailTotalCount <= 0) {
        return false;
    }
    return static_cast<int>(m_detailItems.size()) < *m_detailTotalCount;
}

void ExtensionCatalogueView::appendDetailTrackRows(const QVector<Item> &chunk)
{
    if (!m_detailTable || chunk.isEmpty()) return;
    const int startRow = static_cast<int>(m_detailItems.size());
    m_detailItems.append(chunk);
    const bool isAlbumDetail = m_detailRoot
        && (m_detailRoot->kind == SubjectKind::Release || m_detailRoot->kind == SubjectKind::ReleaseGroup);

    const auto ratings = lookupRatingsForItems(chunk);
    QVector<CatalogueTrackRow> rows;
    rows.reserve(chunk.size());
    for (int i = 0; i < static_cast<int>(chunk.size()); ++i) {
        rows.append(buildTrackRow(startRow + i, chunk.at(i), isAlbumDetail, ratings));
    }
    m_detailTable->appendRows(rows);
    for (int i = 0; i < static_cast<int>(chunk.size()); ++i) {
        const int srcIdx = startRow + i;
        const auto &trackItem = chunk.at(i);
        addCover(trackItem, ExtensionArtwork::Size::Row,
                 {.title = itemTitle(trackItem), .mediaPath = mediaUriForItem(m_extension, trackItem),
                  .trackTable = m_detailTable, .trackRow = srcIdx}, true);
    }
}

void ExtensionCatalogueView::updateDetailFooter()
{
    const int shown = static_cast<int>(m_detailItems.size());
    const bool hasMore = !m_detailNext.isNull();
    if (m_detailHeroMeta && m_detailRoot && m_detailTable) {
        QStringList metaBits{kindLabel(m_detailRoot->kind)};
        if (const auto version = fact(m_detailRoot->fields.version); !version.isEmpty()) metaBits.append(version);
        if (m_detailTotalCount && *m_detailTotalCount > 0) {
            metaBits.append(*m_detailTotalCount == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(*m_detailTotalCount));
        } else if (shown > 0) {
            metaBits.append(hasMore ? u"%1+ tracks"_s.arg(shown) : (shown == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(shown)));
        }
        if (const auto dur = formatDuration(*m_detailRoot); !dur.isEmpty()) metaBits.append(dur);
        m_detailHeroMeta->setText(metaBits.join(u" · "_s));
    }

    if (!m_detailFooterWidget || !m_detailCountLabel || !m_detailLoadMoreBtn) return;

    if (!m_detailDynamic && m_detailTotalCount && *m_detailTotalCount > 0) {
        const bool remainingFinite = hasMore && shown < *m_detailTotalCount;
        // Finite albums and playlists with a known count auto-load on scroll once scrollable;
        // hide the footer when complete. When all currently loaded rows already fit on screen
        // with no scrollbar yet (e.g. compact rows on a large display), keep the manual Load
        // more button visible instead of auto-paginating in a background loop.
        if (!remainingFinite && !m_detailLoadingMore && !(m_detailLoadFailed && hasMore)) {
            m_detailFooterWidget->hide();
            return;
        }
        m_detailFooterWidget->show();
        if (m_detailLoadingMore) {
            m_detailCountLabel->setText(u"Loading more tracks…"_s);
            m_detailLoadMoreBtn->hide();
        } else if (m_detailLoadFailed && hasMore) {
            m_detailCountLabel->setText(u"Could not load remaining tracks."_s);
            m_detailLoadMoreBtn->setText(u"Retry"_s);
            m_detailLoadMoreBtn->setEnabled(true);
            m_detailLoadMoreBtn->show();
        } else {
            m_detailCountLabel->setText(u"Showing %1 of %2 tracks"_s.arg(shown).arg(*m_detailTotalCount));
            const bool scrollable = m_detailTable && m_detailTable->verticalScrollBar()
                && m_detailTable->verticalScrollBar()->maximum() > 0;
            m_detailLoadMoreBtn->setText(u"Load more tracks"_s);
            m_detailLoadMoreBtn->setEnabled(true);
            m_detailLoadMoreBtn->setVisible(!scrollable);
        }
        return;
    }

    // Dynamic feeds (radio mixes, saved mixes) and unknown-size playlists
    // never auto-paginate; they always use explicit manual generation/loading.
    if (!hasMore && !m_detailLoadingMore && !m_detailLoadFailed) {
        m_detailFooterWidget->hide();
        return;
    }
    m_detailFooterWidget->show();
    if (m_detailLoadFailed && hasMore) {
        m_detailCountLabel->setText(m_detailDynamic
            ? u"Could not generate more tracks."_s
            : u"Could not load more tracks."_s);
        m_detailLoadMoreBtn->setText(u"Retry"_s);
        m_detailLoadMoreBtn->setEnabled(true);
        m_detailLoadMoreBtn->show();
        return;
    }
    if (hasMore) {
        m_detailCountLabel->setText(u"Showing %1+ tracks"_s.arg(shown));
    } else {
        m_detailCountLabel->setText(shown == 1 ? u"1 track"_s : u"%1 tracks"_s.arg(shown));
    }
    m_detailLoadMoreBtn->setVisible(hasMore || m_detailLoadingMore);
    m_detailLoadMoreBtn->setEnabled(hasMore && !m_detailLoadingMore);
    if (m_detailDynamic) {
        m_detailLoadMoreBtn->setText(m_detailLoadingMore ? u"Getting more…"_s : u"Get more tracks"_s);
    } else {
        m_detailLoadMoreBtn->setText(m_detailLoadingMore ? u"Loading more…"_s : u"Load more tracks"_s);
    }
}

ExtensionCatalogueView::SelectionSource ExtensionCatalogueView::currentSelectionSource(bool detail) const
{
    return {
        m_route,
        detail ? m_detailCovers.serial : m_pageCovers.serial,
        detail ? m_detailRootGeneration : m_pageGeneration,
        detail,
        m_session,
    };
}

bool ExtensionCatalogueView::isCurrentSelectionSource(const SelectionSource &source, bool allowAppendSerial) const
{
    if (!m_ready || source.route.isNull() || !source.serial) return false;
    const bool onDetail = m_stack->currentWidget() == m_detail;
    const quint64 liveSerial = source.detail ? m_detailCovers.serial : m_pageCovers.serial;
    const quint64 liveGeneration = source.detail ? m_detailRootGeneration : m_pageGeneration;
    if (m_route != source.route || m_session != source.session
        || onDetail != source.detail || liveGeneration != source.generation || !liveSerial) {
        return false;
    }
    return allowAppendSerial || liveSerial == source.serial;
}

void ExtensionCatalogueView::emitStaleDirectAction(const SelectionSource &source, const QVector<IndexedItem> &items,
                                                   const QString &action, const QString &description)
{
    if (!m_client || items.isEmpty() || action.isEmpty()) return;
    DirectActionSelection sel;
    sel.route = source.route;
    sel.serial = 0; // Invalidated token so the host refuses without resolving against a replacement view.
    sel.detail = source.detail;
    sel.session = source.session;
    sel.items.reserve(items.size());
    for (const auto &entry : items)
        sel.items.append(DirectActionItem::fromItem(entry.item, entry.row));
    sel.action = action;
    sel.revision = m_client->snapshot().queue.revision;
    emit directActionRequested(std::move(sel), description);
}

void ExtensionCatalogueView::triggerDetailTrackPlay(int row, std::optional<SelectionSource> expectedSource,
                                                    std::optional<IndexedItem> expectedEntry, bool allowAppendSerial)
{
    if (!m_client) return;
    if (expectedSource) {
        const bool rowValid = row >= 0 && row < m_detailItems.size() && isPlayableTrack(m_detailItems.at(row));
        const bool itemMatches = rowValid && (!expectedEntry
            || DirectActionItem::fromItem(m_detailItems.at(row), row)
                == DirectActionItem::fromItem(expectedEntry->item, expectedEntry->row));
        if (!isCurrentSelectionSource(*expectedSource, allowAppendSerial) || !itemMatches) {
            const IndexedItem fallback = expectedEntry.value_or(IndexedItem{row, {}});
            emitStaleDirectAction(*expectedSource, {fallback}, u"play_now"_s,
                expectedEntry ? itemTitle(expectedEntry->item) : u"Selected track"_s);
            return;
        }
    }
    if (!m_ready || row < 0 || row >= m_detailItems.size()) return;
    if (!isPlayableTrack(m_detailItems.at(row))) return;

    QVector<DirectActionItem> selected;
    selected.reserve(m_detailItems.size());
    int mappedStart = 0;
    for (int i = 0; i < m_detailItems.size(); ++i) {
        if (!isPlayableTrack(m_detailItems.at(i))) continue;
        if (i == row) mappedStart = static_cast<int>(selected.size());
        selected.append(DirectActionItem::fromItem(m_detailItems.at(i), i));
    }
    if (selected.isEmpty()) return;

    DirectActionSelection sel;
    sel.route = m_route;
    sel.serial = m_detailCovers.serial;
    sel.detail = true;
    sel.session = m_session;
    sel.items = std::move(selected);
    sel.startIndex = mappedStart;
    sel.action = u"play_now"_s;
    sel.revision = m_client->snapshot().queue.revision;
    if (!m_detailNext.isNull() && m_detailRoot) {
        sel.continuationDetailRef = m_detailRoot->source.ref;
        sel.continuationDetailKind = m_detailRoot->kind;
        sel.continuationNext = m_detailNext;
        sel.continuationLimit = 50;
        sel.continuationDynamic = m_detailDynamic;
    }
    emit directActionRequested(std::move(sel), itemTitle(m_detailItems.at(row)));
}

void ExtensionCatalogueView::triggerLikedTrackPlay(int sourceIndex, std::optional<SelectionSource> expectedSource,
                                                   std::optional<IndexedItem> expectedEntry)
{
    if (!m_client) return;
    if (expectedSource) {
        const bool rowValid = sourceIndex >= 0 && sourceIndex < m_items.size()
            && m_destination == u"liked"_s && isPlayableTrack(m_items.at(sourceIndex));
        const bool itemMatches = rowValid && (!expectedEntry
            || DirectActionItem::fromItem(m_items.at(sourceIndex), sourceIndex)
                == DirectActionItem::fromItem(expectedEntry->item, expectedEntry->row));
        if (!isCurrentSelectionSource(*expectedSource) || !itemMatches) {
            const IndexedItem fallback = expectedEntry.value_or(IndexedItem{sourceIndex, {}});
            emitStaleDirectAction(*expectedSource, {fallback}, u"play_now"_s,
                expectedEntry ? itemTitle(expectedEntry->item) : u"Selected track"_s);
            return;
        }
    }
    if (!m_ready || sourceIndex < 0 || sourceIndex >= m_items.size()) return;
    if (!isPlayableTrack(m_items.at(sourceIndex))) return;

    QVector<DirectActionItem> selected;
    selected.reserve(m_items.size());
    int mappedStart = 0;
    for (int i = 0; i < m_items.size(); ++i) {
        if (!isPlayableTrack(m_items.at(i))) continue;
        if (i == sourceIndex) mappedStart = static_cast<int>(selected.size());
        selected.append(DirectActionItem::fromItem(m_items.at(i), i));
    }
    if (selected.isEmpty()) return;

    DirectActionSelection sel;
    sel.route = m_route;
    sel.serial = m_pageCovers.serial;
    sel.detail = false;
    sel.session = m_session;
    sel.items = std::move(selected);
    sel.startIndex = mappedStart;
    sel.action = u"play_now"_s;
    sel.revision = m_client->snapshot().queue.revision;
    if (!m_next.isNull()) {
        sel.continuationDestination = m_destination;
        sel.continuationNext = m_next;
        sel.continuationLimit = 25;
        sel.continuationDynamic = false;
    }
    emit directActionRequested(std::move(sel), itemTitle(m_items.at(sourceIndex)));
}

void ExtensionCatalogueView::triggerQuickPlay(const Item &item, bool detail,
                                              std::optional<qsizetype> row, const QString &actionOverride,
                                              std::optional<SelectionSource> expectedSource, bool allowAppendSerial)
{
    if (!m_client) return;
    QString act = actionOverride;
    if (act.isEmpty()) {
        if (isPlayableTrack(item)) act = u"play_now"_s;
        else if (isPlayableCollection(item) && hasCatalogueAction(u"play-collection"_s)) act = u"play-collection"_s;
        else return;
    }
    if (expectedSource) {
        if (!isCurrentSelectionSource(*expectedSource, allowAppendSerial)) {
            emitStaleDirectAction(*expectedSource, {{row, item}}, act, itemTitle(item));
            return;
        }
    } else if (!m_ready) {
        return;
    }
    DirectActionSelection sel;
    sel.route = expectedSource ? expectedSource->route : m_route;
    sel.serial = expectedSource
        ? (allowAppendSerial ? (detail ? m_detailCovers.serial : m_pageCovers.serial) : expectedSource->serial)
        : (detail ? m_detailCovers.serial : m_pageCovers.serial);
    sel.detail = detail;
    sel.session = expectedSource ? expectedSource->session : m_session;
    sel.items = {DirectActionItem::fromItem(item, row)};
    sel.action = act;
    sel.revision = m_client->snapshot().queue.revision;
    emit directActionRequested(std::move(sel), itemTitle(item));
}

void ExtensionCatalogueView::appendGoToNavigationActions(QMenu *menu, const Item &item, bool excludeCurrentDetail)
{
    if (!menu) return;

    const auto routing = m_client ? m_client->serviceRouting() : nullptr;
    std::optional<std::pair<Reference, QString>> albumNav;
    if (item.release && item.release->ref && !item.release->ref->key.isEmpty()) {
        Reference ref = *item.release->ref;
        if (ref.service.isEmpty())
            ref.service = serviceNameForItem(item, m_extension, routing.get(), SubjectKind::Release);
        const bool sameAsCurrent = excludeCurrentDetail && m_detailRoot
            && (m_detailRoot->kind == SubjectKind::Release || m_detailRoot->kind == SubjectKind::ReleaseGroup)
            && m_detailRoot->source.ref.key == ref.key;
        if (!sameAsCurrent) {
            albumNav = {ref, item.release->title};
        }
    }

    struct ArtistNav {
        Reference ref;
        QString name;
        QString accountPin;
    };
    QVector<ArtistNav> artistNavs;
    QSet<QString> seenArtistKeys;
    const QStringList declaredServices = routing ? routing->declaredServices(m_extension) : QStringList{};
    const auto extEntry = routing ? routing->extension(m_extension) : std::nullopt;
    const bool usesAccountConnections = extEntry && extEntry->hasAccountConnections();
    if (const auto *cr = std::get_if<QVector<Credit>>(&item.fields.credits)) {
        for (const auto &credit : *cr) {
            if (!credit.artist || credit.artist->ref.key.isEmpty() || credit.artist->ref.key.startsWith(u"name-"_s)) continue;
            Reference ref = credit.artist->ref;
            if (ref.service.isEmpty())
                ref.service = serviceNameForItem(item, m_extension, routing.get(), SubjectKind::Artist);
            const bool artistPublic = routing
                && isEffectivePublicCatalogueSource(*routing, m_extension, *credit.artist)
                && isPublicCatalogueArtist(declaredServices, *credit.artist);
            QString accountPin;
            if (!artistPublic && usesAccountConnections) {
                if (m_session.connection.id.isEmpty()
                    || m_session.connection.id == extensionOwnerAccountToken) {
                    continue;
                }
                accountPin = m_session.connection.id;
            }
            const QString dedupKey = ref.service + u'\0' + ref.item + u'\0' + ref.key + u'\0' + accountPin;
            if (seenArtistKeys.contains(dedupKey)) continue;
            seenArtistKeys.insert(dedupKey);
            const bool sameAsCurrent = excludeCurrentDetail && m_detailRoot
                && m_detailRoot->kind == SubjectKind::Artist
                && m_detailRoot->source.ref == ref
                && m_detailAccountPin == accountPin;
            if (sameAsCurrent) continue;
            artistNavs.append({std::move(ref), credit.name, std::move(accountPin)});
        }
    }

    if (!albumNav && artistNavs.isEmpty()) return;

    if (!menu->isEmpty()) menu->addSeparator();
    if (albumNav) {
        const auto [ref, title] = *albumNav;
        menu->addAction(u"Go to album"_s, this, [this, ref, title] {
            requestDetailRef(ref, SubjectKind::Release, title, true);
        });
    }
    if (artistNavs.size() == 1) {
        const auto [ref, name, pin] = artistNavs.first();
        menu->addAction(u"Go to artist"_s, this, [this, ref, name, pin] {
            requestDetailRef(ref, SubjectKind::Artist, name, true, pin);
        });
    } else if (artistNavs.size() > 1) {
        auto *artistMenu = menu->addMenu(u"Go to artist"_s);
        for (const auto &[ref, name, pin] : artistNavs) {
            QString label = name.isEmpty() ? u"Artist"_s : name;
            label.replace(u'&', u"&&"_s);
            artistMenu->addAction(label, this, [this, ref, name, pin] {
                requestDetailRef(ref, SubjectKind::Artist, name, true, pin);
            });
        }
    }
}

void ExtensionCatalogueView::showItemContextMenu(const QPoint &globalPos, const QVector<IndexedItem> &items,
                                                 bool detail, int singleSourceIndex)
{
    if (items.isEmpty() || !m_client || !m_ready) return;
    const SelectionSource source = currentSelectionSource(detail);
    QMenu menu(this);
    const bool single = items.size() == 1;
    const IndexedItem &firstEntry = items.first();
    const Item &first = firstEntry.item;
    const bool isDifferentFromCurrentDetail = !detail || !m_detailRoot
        || m_detailRoot->source.ref.key != first.source.ref.key;

    bool allPlayableTracks = std::ranges::all_of(items, [](const IndexedItem &entry) {
        return isPlayableTrack(entry.item);
    });
    if (allPlayableTracks) {
        const auto submitMulti = [this, items, detail, source](const QString &act) {
            if (!m_client) return;
            const QString desc = items.size() == 1 ? itemTitle(items.first().item) : u"%1 tracks"_s.arg(items.size());
            if (!isCurrentSelectionSource(source)) {
                emitStaleDirectAction(source, items, act, desc);
                return;
            }
            DirectActionSelection sel;
            sel.route = source.route;
            sel.serial = source.serial;
            sel.detail = detail;
            sel.session = source.session;
            sel.items.reserve(items.size());
            for (const auto &entry : items)
                sel.items.append(DirectActionItem::fromItem(entry.item, entry.row));
            sel.action = act;
            sel.revision = m_client->snapshot().queue.revision;
            emit directActionRequested(std::move(sel), desc);
        };
        if (single && singleSourceIndex >= 0 && detail) {
            menu.addAction(u"Play now"_s, this, [this, singleSourceIndex, source, firstEntry] {
                triggerDetailTrackPlay(singleSourceIndex, source, firstEntry);
            });
        } else if (single && singleSourceIndex >= 0 && !detail && m_destination == u"liked"_s) {
            menu.addAction(u"Play now"_s, this, [this, singleSourceIndex, source, firstEntry] {
                triggerLikedTrackPlay(singleSourceIndex, source, firstEntry);
            });
        } else {
            menu.addAction(single ? u"Play now"_s : u"Play %1 tracks now"_s.arg(items.size()),
                           this, [submitMulti] { submitMulti(u"play_now"_s); });
        }
        menu.addAction(u"Play next"_s, this, [submitMulti] { submitMulti(u"play_next"_s); });
        menu.addAction(u"Add to queue"_s, this, [submitMulti] { submitMulti(u"enqueue"_s); });
        if (single && hasCatalogueAction(u"start-radio"_s)) {
            menu.addSeparator();
            menu.addAction(u"Start song radio"_s, this, [this, first, source] {
                if (!isCurrentSelectionSource(source)) return;
                emit startExtensionRadioRequested(m_extension, trackFromCatalogueItem(first));
            });
        }
        if (single) {
            appendGoToNavigationActions(&menu, first, detail);
        }
        if (single && !detail) {
            menu.addSeparator();
            menu.addAction(u"Open details"_s, this, [this, first, source] {
                if (!isCurrentSelectionSource(source)) return;
                requestDetail(first);
            });
        }
        if (single) {
            menu.addSeparator();
            emit personalMenuRequested(menu, trackFromCatalogueItem(first));
        }
    } else if (single && isPlayableCollection(first)) {
        if (hasCatalogueAction(u"play-collection"_s))
            menu.addAction(u"Play now"_s, this, [this, firstEntry, detail, source] {
                triggerQuickPlay(firstEntry.item, detail, firstEntry.row, u"play-collection"_s, source);
            });
        if (hasCatalogueAction(u"play-collection-next"_s))
            menu.addAction(u"Play next"_s, this, [this, firstEntry, detail, source] {
                triggerQuickPlay(firstEntry.item, detail, firstEntry.row, u"play-collection-next"_s, source);
            });
        if (hasCatalogueAction(u"enqueue-collection"_s))
            menu.addAction(u"Add to queue"_s, this, [this, firstEntry, detail, source] {
                triggerQuickPlay(firstEntry.item, detail, firstEntry.row, u"enqueue-collection"_s, source);
            });
        if (hasCatalogueAction(u"start-radio"_s)) {
            menu.addSeparator();
            menu.addAction(u"Start radio"_s, this, [this, firstEntry, detail, source] {
                triggerQuickPlay(firstEntry.item, detail, firstEntry.row, u"start-radio"_s, source);
            });
        }
        appendGoToNavigationActions(&menu, first, detail);
        if (isDifferentFromCurrentDetail) {
            menu.addSeparator();
            menu.addAction(u"Open details"_s, this, [this, first, source] {
                if (!isCurrentSelectionSource(source)) return;
                requestDetail(first);
            });
        }
    } else if (single) {
        if (hasCatalogueAction(u"start-radio"_s) && first.kind == SubjectKind::Artist) {
            menu.addAction(u"Start artist radio"_s, this, [this, firstEntry, detail, source] {
                triggerQuickPlay(firstEntry.item, detail, firstEntry.row, u"start-radio"_s, source);
            });
        }
        if (isDifferentFromCurrentDetail) {
            if (!menu.isEmpty()) menu.addSeparator();
            menu.addAction(u"Open details"_s, this, [this, first, source] {
                if (!isCurrentSelectionSource(source)) return;
                requestDetail(first);
            });
        }
    }

    if (!menu.isEmpty()) menu.exec(globalPos);
}

void ExtensionCatalogueView::render(QVBoxLayout *layout, const QVector<Component> &components, const Item *detail)
{
    using enum Component::Kind;
    for (const auto &component : components) {
        switch (component.kind) {
        case Group: {
            auto *group = new QVBoxLayout;
            group->setSpacing(6);
            layout->addLayout(group);
            render(group, component.children, detail);
            break;
        }
        case Heading: {
            auto *hdr = makeLabel(component.text, true, 1.12);
            hdr->setContentsMargins(0, 6, 0, 2);
            layout->addWidget(hdr);
            break;
        }
        case Text: {
            QLabel *txt = containsDotSeparator(component.text)
                ? makeMutedDotLabel(component.text, 0.94, 0.72)
                : makeLabel(component.text);
            txt->setMaximumWidth(780);
            layout->addWidget(txt);
            break;
        }
        case Header: {
            auto *header = new QHBoxLayout;
            header->setSpacing(12);
            layout->addLayout(header);
            if (component.subject && component.subject->cover) {
                const auto &subject = detail ? *detail : m_items.at(component.subject->row);
                coverLabel(header, subject, ExtensionArtwork::Size::Header, detail != nullptr);
            }
            auto *titles = new QVBoxLayout;
            titles->addWidget(makeLabel(component.text, true, 1.08));
            if (!component.subtitle.isEmpty()) {
                titles->addWidget(containsDotSeparator(component.subtitle)
                    ? makeMutedDotLabel(component.subtitle, 0.94, 0.72)
                    : makeLabel(component.subtitle));
            }
            header->addLayout(titles, 1);
            break;
        }
        case List: case Grid:
            if (!detail && !component.rows.isEmpty()) collection(layout, component.rows, component.kind == Grid);
            break;
        case Action:
            action(layout, component, detail);
            break;
        }
    }
}

void ExtensionCatalogueView::collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid)
{
    const bool stretchable = !grid || (m_pageSectionCount == 1);
    QWidget *widget = buildCollectionWidget(rows, grid, stretchable);
    layout->addWidget(widget, stretchable ? 1 : 0);
}

bool ExtensionCatalogueView::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Show || event->type() == QEvent::Resize) {
        queueCovers();
    } else if (event->type() == QEvent::Wheel && m_detailHeroClip && m_detailTable
               && m_detailUnifiedScroller && m_stack->currentWidget() == m_detail
               && (object == m_detailHeroClip || object == m_detailTable->viewport())) {
        auto *we = static_cast<QWheelEvent *>(event);
        if (!we->modifiers().testFlag(Qt::ControlModifier) && !we->modifiers().testFlag(Qt::ShiftModifier)) {
            const QPoint pd = we->pixelDelta();
            const QPoint ad = we->angleDelta();
            const int rawX = pd.x() != 0 ? pd.x() : ad.x();
            const int rawY = pd.y() != 0 ? pd.y() : ad.y();
            if (rawY != 0 && std::abs(rawY) >= std::abs(rawX)) {
                const int notchPx = SmoothScrollDriver::defaultWheelStepPixels();
                double deltaPx = 0.0;
                bool immediate = false;
                if (pd.y() != 0) {
                    deltaPx = -static_cast<double>(pd.y());
                    immediate = (we->phase() != Qt::NoScrollPhase);
                } else {
                    deltaPx = -(static_cast<double>(ad.y()) / 120.0) * static_cast<double>(notchPx);
                }
                if (deltaPx != 0.0) {
                    const bool moved = m_detailUnifiedScroller->applyWheelDelta(deltaPx, immediate);
                    touchInteraction();
                    if (moved || !m_detailScroll || m_detailScroll->verticalScrollBar()->maximum() <= 0) {
                        we->accept();
                        return true;
                    }
                }
            }
        }
    }
    return QWidget::eventFilter(object, event);
}

void ExtensionCatalogueView::watchCovers(QWidget *widget)
{
    widget->installEventFilter(this);
}

void ExtensionCatalogueView::queueCovers(bool deferred)
{
    if (!m_coverTimer) return;
    if (!deferred) {
        if (!m_coverTimer->isActive() || !m_coverTimerImmediate) {
            m_coverTimerImmediate = true;
            m_coverTimer->start(0);
        }
        return;
    }
    if (m_coverTimer->isActive() && m_coverTimerImmediate) return;
    m_coverTimer->start(45);
}

void ExtensionCatalogueView::loadCovers()
{
    using namespace ExtensionArtwork;
    if (!m_client || m_route.isNull() || !isVisible()) return;
    const bool detail = m_stack->currentWidget() == m_detail;
    auto &surface = detail ? m_detailCovers : m_pageCovers;
    if (!surface.serial) return;
    for (qsizetype index = 0; index < surface.covers.size() && m_coverJobs.size() < maxPending; ++index) {
        auto &cover = surface.covers[index];
        if (cover.requested || !std::ranges::any_of(cover.targets, [](const auto &target) {
                if (target.label) return !target.label->visibleRegion().isEmpty();
                if (target.trackTable && target.trackRow >= 0 && target.trackTable->model()) {
                    const int visibleRow = target.trackTable->visibleRowForSourceIndex(target.trackRow);
                    if (visibleRow < 0) return false;
                    const QModelIndex idx = target.trackTable->model()->index(visibleRow, 0);
                    if (!idx.isValid()) return false;
                    const auto bounds = target.trackTable->visualRect(idx);
                    return target.trackTable->viewport()->visibleRegion().intersects(bounds.adjusted(-48, -96, 48, 96));
                }
                if (target.list && target.row) {
                    const auto bounds = target.list->visualItemRect(target.row);
                    return target.list->viewport()->visibleRegion().intersects(bounds.adjusted(-48, -48, 48, 48));
                }
                return false;
            })) continue;
        cover.requested = true;
        const auto token = ++m_coverToken;
        const auto key = cacheKey(m_session, cover.descriptor, cover.size);
        m_coverJobs.insert(token, {m_route, surface.serial, detail, index, key});
        qCDebug(catalogueArtworkLog) << "Pending catalogue renditions" << m_coverJobs.size();
        if (key && m_cache) m_cache->lookupExtensionRendition(m_route, token, *key);
        else sendCover(m_route, token);
    }
}

void ExtensionCatalogueView::sendCover(QUuid route, quint64 token, QImage cached)
{
    using namespace ExtensionArtwork;
    const auto job = m_coverJobs.constFind(token);
    if (job == m_coverJobs.cend() || job->route != route) return;
    const auto &surface = job->detail ? m_detailCovers : m_pageCovers;
    if (route != m_route || job->serial != surface.serial || !m_client) {
        m_coverJobs.remove(token);
        queueCovers();
        return;
    }
    const auto &cover = surface.covers.at(job->index);
    RouteRequest request{m_route, cover.descriptor.handle, surface.serial, token, job->detail, cover.size, {}};
    if (!cached.isNull() && job->cacheKey) {
        const auto image = std::move(cached).convertToFormat(QImage::Format_RGBA8888);
        request.cached.emplace(CachedRendition{*job->cacheKey,
            QByteArray(reinterpret_cast<const char *>(image.constBits()), image.sizeInBytes())});
    }
    m_client->requestCatalogueArtwork(std::move(request));
}

void ExtensionCatalogueView::acceptCover(ExtensionArtwork::RouteImage update)
{
    if (update.token == 0) {
        for (auto &tab : m_tabCache) {
            if (tab.route == update.route || (!m_extension.isEmpty() && tab.extensionId == m_extension)) {
                tab.resolvedCovers.clear();
            }
        }
        if (update.route != m_route) return;
        m_pageResolvedCovers.clear();
        if (!m_extension.isEmpty()) {
            ExtensionCoverRegistry::instance().clearExtension(m_extension);
        }
        for (auto *surface : {&m_pageCovers, &m_detailCovers}) {
            surface->serial = 0;
            for (const auto &cover : surface->covers)
                for (const auto &target : cover.targets) setCover(target, cover.size, {});
            surface->covers.clear();
        }
        return;
    }
    const auto job = m_coverJobs.find(update.token);
    if (job == m_coverJobs.end() || job->route != update.route) return;
    const auto completed = job.value();
    m_coverJobs.erase(job);
    queueCovers();
    const auto &surface = completed.detail ? m_detailCovers : m_pageCovers;
    if (update.route != m_route || completed.serial != surface.serial || update.rgba.isEmpty()) return;
    const auto &cover = surface.covers.at(completed.index);
    const int side = static_cast<int>(cover.size);
    if (update.rgba.size() != side * side * 4) return;
    auto image = QImage(reinterpret_cast<const uchar *>(update.rgba.constData()), side, side, QImage::Format_RGBA8888).copy();
    if (m_cache && update.admission) m_cache->storeExtensionRendition(*update.admission, image);
    const QPixmap pm = QPixmap::fromImage(std::move(image));
    if (!completed.detail && !pm.isNull() && !cover.descriptor.handle.isNull()) {
        m_pageResolvedCovers.insert({cover.descriptor.handle, static_cast<int>(cover.size)}, pm);
    }
    const QIcon icon(pm);
    for (const auto &target : cover.targets) {
        setCover(target, cover.size, icon);
        if (!pm.isNull()
            && (!target.mediaPath.isEmpty() || !cover.descriptor.ref.isEmpty() || !target.albumKey.isEmpty())) {
            ExtensionCoverRegistry::instance().remember(
                target.mediaPath, m_extension, cover.descriptor.ref, pm, target.albumKey, m_session.connection.id);
        }
    }
}

void ExtensionCatalogueView::setCover(const CoverTarget &target, ExtensionArtwork::Size size, const QIcon &icon)
{
    const auto description = (icon.isNull() ? u"Artwork unavailable for %1"_s : u"Cover artwork for %1"_s).arg(target.title);
    if (target.label) {
        const int side = target.label->width() > 0 ? target.label->width() : static_cast<int>(size);
        if (icon.isNull()) {
            target.label->setProperty("cataloguePlaceholderSide", side);
            QPixmap placeholder(side, side);
            placeholder.fill(Qt::transparent);
            QPainter p(&placeholder);
            p.setRenderHint(QPainter::Antialiasing, true);
            paintPlaceholderCover(&p, QRectF(0, 0, side, side), QApplication::palette(this), 8.0);
            target.label->setPixmap(placeholder);
        } else {
            target.label->setProperty("cataloguePlaceholderSide", 0);
            target.label->setPixmap(roundedPixmap(icon.pixmap(static_cast<int>(size)), side, 8.0));
        }
        target.label->setAccessibleName(description);
    } else if (target.trackTable && target.trackRow >= 0) {
        const int side = static_cast<int>(size);
        target.trackTable->setRowCoverBySourceIndex(target.trackRow, icon.isNull() ? QPixmap{} : icon.pixmap(side));
    } else if (target.row) {
        target.row->setIcon(icon);
        target.row->setData(Qt::AccessibleDescriptionRole, description);
    }
}

void ExtensionCatalogueView::addCover(const Item &item, ExtensionArtwork::Size size, CoverTarget target, bool detail)
{
    if (target.albumKey.isEmpty()) {
        if (item.release && item.release->ref && !item.release->ref->key.isEmpty()) {
            target.albumKey = item.release->ref->key;
        } else if ((item.kind == SubjectKind::Release || item.kind == SubjectKind::ReleaseGroup)
                   && !item.source.ref.key.isEmpty()) {
            target.albumKey = item.source.ref.key;
        }
    }
    if (!detail && item.artwork && !item.artwork->handle.isNull()) {
        const auto resolvedIt = m_pageResolvedCovers.constFind({item.artwork->handle, static_cast<int>(size)});
        if (resolvedIt != m_pageResolvedCovers.cend() && !resolvedIt.value().isNull()) {
            setCover(target, size, QIcon(resolvedIt.value()));
            return;
        }
    }
    setCover(target, size, {});
    if (!item.artwork || item.artwork->handle.isNull()) return;
    auto &covers = (detail ? m_detailCovers : m_pageCovers).covers;
    const auto &art = *item.artwork;
    const auto match = std::ranges::find_if(covers, [&](const auto &cover) {
        const auto &candidate = cover.descriptor;
        return cover.size == size && candidate.ref == art.ref && candidate.sha256 == art.sha256
            && candidate.width == art.width && candidate.height == art.height;
    });
    if (match == covers.end()) covers.append({art, size, {std::move(target)}});
    else match->targets.append(std::move(target));
}

void ExtensionCatalogueView::coverLabel(QLayout *layout, const Item &item, ExtensionArtwork::Size size,
                                        bool detail, int displaySide)
{
    const int side = displaySide > 0 ? displaySide : static_cast<int>(size);
    auto *cover = makeLabel();
    cover->setFixedSize(side, side);
    cover->setAlignment(Qt::AlignCenter);
    layout->addWidget(cover);
    addCover(item, size, {.title = itemTitle(item), .mediaPath = {}, .label = cover}, detail);
}

void ExtensionCatalogueView::action(QLayout *layout, const Component &component, const Item *detail,
                                    bool primary, const QString &labelOverride)
{
    using enum Component::Action;
    auto text = labelOverride.isEmpty() ? component.text : labelOverride;
    auto *button = new QPushButton(text.replace(u'&', u"&&"_s));
    button->setCursor(Qt::PointingHandCursor);
    if (primary) {
        button->setProperty("cataloguePrimaryButton", true);
        const QPalette pal = QApplication::palette(this);
        button->setStyleSheet(QStringLiteral(
            "QPushButton { background: %1; color: %2; border: none; border-radius: 5px; padding: 6px 18px; font-weight: 600; }")
            .arg(pal.color(QPalette::Highlight).name(QColor::HexRgb),
                 pal.color(QPalette::HighlightedText).name(QColor::HexRgb)));
    }
    if (auto *vbox = qobject_cast<QVBoxLayout *>(layout)) vbox->addWidget(button, 0, Qt::AlignLeft);
    else layout->addWidget(button);

    const auto target = component.target;
    if (component.action == Search) {
        connect(button, &QPushButton::clicked, this, [this, target] {
            touchInteraction();
            m_search->setText(target);
            requestPage(ExtensionCatalogue::Search{target, {}});
        });
    } else if (component.action == OpenDestination && std::ranges::any_of(m_destinations, [&](const auto &destination) {
        return destination.id == target;
    })) {
        connect(button, &QPushButton::clicked, this, [this, target] {
            touchInteraction();
            emit destinationRequested(m_extension, target);
        });
    } else if (component.action != Unavailable && component.action != OpenDestination) {
        QVector<ExtensionActionField> fields;
        if (component.action == Invoke) {
            const auto declaration = std::ranges::find(m_actions, target, &ExtensionAction::id);
            if (declaration == m_actions.end() || !declaration->catalogue) {
                button->setEnabled(false);
                button->setToolTip(u"This action is unavailable in the catalogue."_s);
                return;
            }
            fields = declaration->catalogue->fields;
        }
        const auto subject = component.actionRow < 0 ? Reference{}
            : (detail ? detail->source.ref : m_items.at(component.actionRow).source.ref);
        const auto serial = detail ? m_detailCovers.serial : m_pageCovers.serial;
        const quint64 generation = detail ? m_detailRootGeneration : m_pageGeneration;
        ActionSelection selection{m_route, serial, detail != nullptr, m_session, component.actionIndex, subject, 0};
        connect(button, &QPushButton::clicked, this,
            [this, selection, generation, label = component.text, fields]() mutable {
                touchInteraction();
                const quint64 liveGeneration = selection.detail ? m_detailRootGeneration : m_pageGeneration;
                if (!m_client || !m_ready || m_route != selection.route || m_session != selection.session
                    || selection.detail != (m_stack->currentWidget() == m_detail)
                    || liveGeneration != generation) return;
                selection.serial = selection.detail ? m_detailCovers.serial : m_pageCovers.serial;
                selection.revision = m_client->snapshot().queue.revision;
                emit actionRequested(selection, label, fields);
            });
    } else {
        button->setEnabled(false);
        button->setToolTip(u"This action is unavailable in the catalogue."_s);
    }
}

void ExtensionCatalogueView::addComponentActionToMenu(QMenu *menu, const Component &component, const Item *detail)
{
    using enum Component::Action;
    if (!menu) return;
    QString text = component.text;
    if (text == u"Enqueue all"_s) text = u"Add to queue"_s;
    text.replace(u'&', u"&&"_s);
    auto *act = menu->addAction(text);
    const auto target = component.target;
    if (component.action == Search) {
        connect(act, &QAction::triggered, this, [this, target] {
            touchInteraction();
            m_search->setText(target);
            requestPage(ExtensionCatalogue::Search{target, {}});
        });
    } else if (component.action == OpenDestination && std::ranges::any_of(m_destinations, [&](const auto &destination) {
        return destination.id == target;
    })) {
        connect(act, &QAction::triggered, this, [this, target] {
            touchInteraction();
            emit destinationRequested(m_extension, target);
        });
    } else if (component.action != Unavailable && component.action != OpenDestination) {
        QVector<ExtensionActionField> fields;
        if (component.action == Invoke) {
            const auto declaration = std::ranges::find(m_actions, target, &ExtensionAction::id);
            if (declaration == m_actions.end() || !declaration->catalogue) {
                act->setEnabled(false);
                return;
            }
            fields = declaration->catalogue->fields;
        }
        const auto subject = component.actionRow < 0 ? Reference{}
            : (detail ? detail->source.ref : m_items.at(component.actionRow).source.ref);
        const auto serial = detail ? m_detailCovers.serial : m_pageCovers.serial;
        const quint64 generation = detail ? m_detailRootGeneration : m_pageGeneration;
        ActionSelection selection{m_route, serial, detail != nullptr, m_session, component.actionIndex, subject, 0};
        connect(act, &QAction::triggered, this,
            [this, selection, generation, label = component.text, fields]() mutable {
                touchInteraction();
                const quint64 liveGeneration = selection.detail ? m_detailRootGeneration : m_pageGeneration;
                if (!m_client || !m_ready || m_route != selection.route || m_session != selection.session
                    || selection.detail != (m_stack->currentWidget() == m_detail)
                    || liveGeneration != generation) return;
                selection.serial = selection.detail ? m_detailCovers.serial : m_pageCovers.serial;
                selection.revision = m_client->snapshot().queue.revision;
                emit actionRequested(selection, label, fields);
            });
    } else {
        act->setEnabled(false);
    }
}
