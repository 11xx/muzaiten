#include "ui/NavigationBar.h"
#include "ui/PanelBorderStyle.h"

#include <QAction>
#include <QApplication>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QTimer>
#include <QToolButton>
#include <algorithm>

namespace {

enum class NavIconKind {
    Library,
    Queue,
    Playlists,
    Files,
    Search,
    History,
    Extension
};

QIcon makeNavIcon(NavIconKind kind, const QColor &color)
{
    constexpr int size = 16;
    constexpr qreal dpr = 2.0;
    QPixmap pix(static_cast<int>(size * dpr), static_cast<int>(size * dpr));
    pix.setDevicePixelRatio(dpr);
    pix.fill(Qt::transparent);

    QPainter p(&pix);
    p.setRenderHint(QPainter::Antialiasing, true);
    QPen pen(color, 1.35, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);

    switch (kind) {
    case NavIconKind::Library:
        p.drawRoundedRect(QRectF(2.2, 2.5, 4.6, 4.6), 1.0, 1.0);
        p.drawRoundedRect(QRectF(9.2, 2.5, 4.6, 4.6), 1.0, 1.0);
        p.drawRoundedRect(QRectF(2.2, 9.2, 4.6, 4.6), 1.0, 1.0);
        p.drawRoundedRect(QRectF(9.2, 9.2, 4.6, 4.6), 1.0, 1.0);
        break;
    case NavIconKind::Queue:
        p.drawLine(QPointF(2.2, 3.8), QPointF(13.8, 3.8));
        p.drawLine(QPointF(2.2, 8.0), QPointF(13.8, 8.0));
        p.drawLine(QPointF(2.2, 12.2), QPointF(9.5, 12.2));
        break;
    case NavIconKind::Playlists:
        p.drawLine(QPointF(2.2, 4.0), QPointF(9.0, 4.0));
        p.drawLine(QPointF(2.2, 7.8), QPointF(9.0, 7.8));
        p.drawLine(QPointF(2.2, 11.6), QPointF(6.5, 11.6));
        p.drawLine(QPointF(11.6, 3.8), QPointF(11.6, 11.2));
        p.drawLine(QPointF(11.6, 3.8), QPointF(14.2, 4.8));
        p.setBrush(color);
        p.drawEllipse(QPointF(10.3, 11.6), 1.6, 1.4);
        break;
    case NavIconKind::Files: {
        QPainterPath folder;
        folder.moveTo(2.0, 4.2);
        folder.lineTo(6.2, 4.2);
        folder.lineTo(7.5, 5.8);
        folder.lineTo(14.0, 5.8);
        folder.lineTo(14.0, 12.6);
        folder.lineTo(2.0, 12.6);
        folder.closeSubpath();
        p.drawPath(folder);
        break;
    }
    case NavIconKind::Search:
        p.drawEllipse(QPointF(7.0, 7.0), 4.2, 4.2);
        p.drawLine(QPointF(10.2, 10.2), QPointF(13.8, 13.8));
        break;
    case NavIconKind::History:
        p.drawArc(QRectF(2.6, 2.6, 10.8, 10.8), 30 * 16, 300 * 16);
        p.drawLine(QPointF(8.0, 5.0), QPointF(8.0, 8.2));
        p.drawLine(QPointF(8.0, 8.2), QPointF(10.4, 9.6));
        break;
    case NavIconKind::Extension:
        p.drawEllipse(QPointF(8.0, 8.0), 5.6, 5.6);
        {
            QPainterPath tri;
            tri.moveTo(6.6, 5.4);
            tri.lineTo(11.2, 8.0);
            tri.lineTo(6.6, 10.6);
            tri.closeSubpath();
            p.setBrush(color);
            p.setPen(Qt::NoPen);
            p.drawPath(tri);
        }
        break;
    }
    return QIcon(pix);
}

QToolButton *makeNavButton(const QString &label, const QString &objectName, QWidget *parent)
{
    auto *btn = new QToolButton(parent);
    btn->setObjectName(objectName);
    btn->setText(label);
    btn->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    btn->setIconSize(QSize(14, 14));
    btn->setAutoRaise(true);
    btn->setCheckable(true);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFixedHeight(30);
    return btn;
}

} // namespace

QStringList NavigationBar::defaultTabOrder()
{
    return {
        QStringLiteral("queue"),
        QStringLiteral("library"),
        QStringLiteral("playlists"),
        QStringLiteral("search"),
        QStringLiteral("files"),
        QStringLiteral("history"),
        QStringLiteral("extensions"),
    };
}

QString NavigationBar::tabLabel(const QString &tabId)
{
    if (tabId == QLatin1String("queue")) return QStringLiteral("Queue");
    if (tabId == QLatin1String("library")) return QStringLiteral("Library");
    if (tabId == QLatin1String("playlists")) return QStringLiteral("Playlists");
    if (tabId == QLatin1String("search")) return QStringLiteral("Search");
    if (tabId == QLatin1String("files")) return QStringLiteral("Files");
    if (tabId == QLatin1String("history")) return QStringLiteral("History");
    if (tabId == QLatin1String("extensions")) return QStringLiteral("Extensions");
    return tabId;
}

NavigationBar::NavigationBar(QWidget *parent)
    : QWidget(parent)
    , m_tabOrder(defaultTabOrder())
{
    setObjectName(QStringLiteral("PrimaryNavigationBar"));
    setFixedHeight(34);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setContextMenuPolicy(Qt::CustomContextMenu);
    connect(this, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        QMenu menu(this);
        menu.addAction(QStringLiteral("Customize tabs…"), this, &NavigationBar::customizeTabsRequested);
        menu.addAction(QStringLiteral("Hide tab bar"), this, &NavigationBar::hideTabBarRequested);
        menu.exec(mapToGlobal(pos));
    });

    auto *outer = new QHBoxLayout(this);
    outer->setContentsMargins(10, 2, 10, 2);
    outer->setSpacing(2);

    m_tabLayout = new QHBoxLayout;
    m_tabLayout->setContentsMargins(0, 0, 0, 0);
    m_tabLayout->setSpacing(2);
    outer->addLayout(m_tabLayout);

    m_libraryBtn = makeNavButton(QStringLiteral("Library"), QStringLiteral("navLibrary"), this);
    m_queueBtn = makeNavButton(QStringLiteral("Queue"), QStringLiteral("navQueue"), this);
    m_playlistsBtn = makeNavButton(QStringLiteral("Playlists"), QStringLiteral("navPlaylists"), this);
    m_filesBtn = makeNavButton(QStringLiteral("Files"), QStringLiteral("navFiles"), this);
    m_searchBtn = makeNavButton(QStringLiteral("Search"), QStringLiteral("navSearch"), this);

    m_historyBtn = makeNavButton(QStringLiteral("History"), QStringLiteral("navHistory"), this);
    m_historyBtn->setCheckable(false);

    m_extDivider = new QFrame(this);
    m_extDivider->setFrameShape(QFrame::VLine);
    m_extDivider->setFixedHeight(16);

    m_extensionBtn = makeNavButton(QStringLiteral("Extensions"), QStringLiteral("navExtensions"), this);
    m_extensionBtn->setPopupMode(QToolButton::MenuButtonPopup);

    m_attentionBtn = new QPushButton(this);
    m_attentionBtn->setObjectName(QStringLiteral("navExtensionAttention"));
    m_attentionBtn->setFlat(true);
    m_attentionBtn->setCursor(Qt::PointingHandCursor);
    m_attentionBtn->setFixedHeight(24);
    m_attentionBtn->hide();

    outer->addStretch(1);
    outer->addWidget(m_attentionBtn);

    connect(m_libraryBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Library); });
    connect(m_queueBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Queue); });
    connect(m_playlistsBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Playlists); });
    connect(m_filesBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Files); });
    connect(m_searchBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Search); });
    connect(m_historyBtn, &QToolButton::clicked, this, &NavigationBar::historyRequested);

    connect(m_extensionBtn, &QToolButton::clicked, this, [this] { emit sectionRequested(Section::Extensions); });

    connect(m_attentionBtn, &QPushButton::clicked, this, [this] {
        const QString extId = m_attentionBtn->property("extensionId").toString();
        emit manageExtensionsRequested(extId);
    });

    rebuildTabLayout();
    setActiveSection(Section::Library);
    applyTheme();
}

void NavigationBar::openDefaultExtension()
{
    const auto isCatalogueReady = [](const ExtensionStatus &ext) {
        return extensionCanInvokeActions(ext.state)
            && ext.granted.contains(QStringLiteral("catalogue"))
            && !ext.destinations.isEmpty();
    };
    const ExtensionStatus *chosen = nullptr;
    for (const auto &ext : m_extensions) {
        if (isCatalogueReady(ext)) {
            if (!m_activeExtensionId.isEmpty() && ext.id == m_activeExtensionId) {
                chosen = &ext;
                break;
            }
            if (!chosen) chosen = &ext;
        }
    }
    if (chosen) {
        emit extensionCatalogueRequested(chosen->id, QString());
    } else {
        QString targetId;
        if (!m_extensions.isEmpty()) targetId = m_extensions.first().id;
        emit manageExtensionsRequested(targetId);
    }
}

QToolButton *NavigationBar::buttonForTabId(const QString &tabId) const
{
    if (tabId == QLatin1String("queue")) return m_queueBtn;
    if (tabId == QLatin1String("library")) return m_libraryBtn;
    if (tabId == QLatin1String("playlists")) return m_playlistsBtn;
    if (tabId == QLatin1String("search")) return m_searchBtn;
    if (tabId == QLatin1String("files")) return m_filesBtn;
    if (tabId == QLatin1String("history")) return m_historyBtn;
    if (tabId == QLatin1String("extensions")) return m_extensionBtn;
    return nullptr;
}

QStringList NavigationBar::tabOrder() const
{
    return m_tabOrder;
}

QSet<QString> NavigationBar::hiddenTabs() const
{
    return m_hiddenTabs;
}

void NavigationBar::setTabConfig(const QStringList &order, const QSet<QString> &hidden)
{
    const QStringList defaults = defaultTabOrder();
    QStringList sanitized;
    for (const QString &id : order) {
        if (defaults.contains(id) && !sanitized.contains(id)) {
            sanitized.append(id);
        }
    }
    for (const QString &id : defaults) {
        if (!sanitized.contains(id)) sanitized.append(id);
    }

    QSet<QString> cleanHidden;
    for (const QString &id : hidden) {
        if (defaults.contains(id)) cleanHidden.insert(id);
    }
    if (cleanHidden.size() >= sanitized.size()) {
        cleanHidden.clear();
    }

    m_tabOrder = std::move(sanitized);
    m_hiddenTabs = std::move(cleanHidden);
    rebuildTabLayout();
}

QString NavigationBar::tabConfigJson() const
{
    QJsonObject obj;
    QJsonArray orderArr;
    for (const QString &id : m_tabOrder) orderArr.append(id);
    QJsonArray hiddenArr;
    for (const QString &id : m_hiddenTabs) hiddenArr.append(id);
    obj.insert(QStringLiteral("order"), orderArr);
    obj.insert(QStringLiteral("hidden"), hiddenArr);
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

void NavigationBar::applyTabConfigJson(const QString &json)
{
    const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
    if (!doc.isObject()) {
        setTabConfig(defaultTabOrder(), {});
        return;
    }
    const QJsonObject obj = doc.object();
    QStringList order;
    for (const QJsonValue &v : obj.value(QStringLiteral("order")).toArray()) {
        order.append(v.toString());
    }
    QSet<QString> hidden;
    for (const QJsonValue &v : obj.value(QStringLiteral("hidden")).toArray()) {
        hidden.insert(v.toString());
    }
    setTabConfig(order, hidden);
}

void NavigationBar::rebuildTabLayout()
{
    if (!m_tabLayout) return;
    while (QLayoutItem *item = m_tabLayout->takeAt(0)) {
        delete item;
    }

    int visibleBeforeExt = 0;
    for (const QString &id : m_tabOrder) {
        QToolButton *btn = buttonForTabId(id);
        if (!btn) continue;
        const bool visible = !m_hiddenTabs.contains(id);
        btn->setVisible(visible);
        if (id == QLatin1String("extensions")) {
            const bool showDiv = visible && visibleBeforeExt > 0;
            m_extDivider->setVisible(showDiv);
            if (showDiv) {
                m_tabLayout->addSpacing(6);
                m_tabLayout->addWidget(m_extDivider);
                m_tabLayout->addSpacing(6);
            }
            m_tabLayout->addWidget(btn);
        } else {
            if (visible) ++visibleBeforeExt;
            m_tabLayout->addWidget(btn);
        }
    }
    if (m_hiddenTabs.contains(QStringLiteral("extensions")) || visibleBeforeExt == 0) {
        m_extDivider->hide();
    }
}

void NavigationBar::setActiveSection(Section section)
{
    m_active = section;
    m_libraryBtn->setChecked(section == Section::Library);
    m_queueBtn->setChecked(section == Section::Queue);
    m_playlistsBtn->setChecked(section == Section::Playlists);
    m_filesBtn->setChecked(section == Section::Files);
    m_searchBtn->setChecked(section == Section::Search);
    m_extensionBtn->setChecked(section == Section::Extensions);
    scheduleThemeRefresh();
}

void NavigationBar::setExtensions(const QVector<ExtensionStatus> &extensions, const QString &activeExtensionId)
{
    m_extensions = extensions;
    if (!activeExtensionId.isEmpty()) m_activeExtensionId = activeExtensionId;
    rebuildExtensionControls();
    scheduleThemeRefresh();
}

void NavigationBar::rebuildExtensionControls()
{
    QVector<const ExtensionStatus *> catalogueExts;
    const ExtensionStatus *needsUpdate = nullptr;
    const ExtensionStatus *needsApproval = nullptr;

    for (const auto &ext : m_extensions) {
        if (!needsUpdate && (ext.updateAvailable || ext.state == ExtensionStatus::State::NeedsUpdate)) needsUpdate = &ext;
        if (ext.state == ExtensionStatus::State::NeedsApproval && !needsApproval) needsApproval = &ext;
        if (extensionCanInvokeActions(ext.state)
            && ext.granted.contains(QStringLiteral("catalogue"))
            && !ext.destinations.isEmpty()) {
            catalogueExts.append(&ext);
        }
    }

    QString label = QStringLiteral("Extensions");
    if (catalogueExts.size() == 1) {
        label = catalogueExts.first()->name;
    } else if (catalogueExts.size() > 1) {
        for (const auto *ext : catalogueExts) {
            if (ext->id == m_activeExtensionId) {
                label = ext->name;
                break;
            }
        }
    }
    label.replace(QLatin1Char('&'), QStringLiteral("&&"));
    m_extensionBtn->setText(label);

    auto *menu = new QMenu(m_extensionBtn);
    for (const auto *ext : catalogueExts) {
        if (catalogueExts.size() == 1) {
            for (const auto &dest : ext->destinations) {
                QString destLabel = dest.label;
                destLabel.replace(QLatin1Char('&'), QStringLiteral("&&"));
                menu->addAction(destLabel, this, [this, extId = ext->id, destId = dest.id] {
                    emit extensionCatalogueRequested(extId, destId);
                });
            }
        } else {
            QString extName = ext->name;
            extName.replace(QLatin1Char('&'), QStringLiteral("&&"));
            auto *sub = menu->addMenu(extName);
            for (const auto &dest : ext->destinations) {
                QString destLabel = dest.label;
                destLabel.replace(QLatin1Char('&'), QStringLiteral("&&"));
                sub->addAction(destLabel, this, [this, extId = ext->id, destId = dest.id] {
                    emit extensionCatalogueRequested(extId, destId);
                });
            }
        }
    }
    if (!catalogueExts.isEmpty()) menu->addSeparator();
    menu->addAction(QStringLiteral("Manage extensions…"), this, [this] {
        emit manageExtensionsRequested(m_activeExtensionId);
    });
    if (auto *old = m_extensionBtn->menu()) old->deleteLater();
    m_extensionBtn->setMenu(menu);
    m_extensionBtn->setPopupMode(catalogueExts.isEmpty() ? QToolButton::InstantPopup : QToolButton::MenuButtonPopup);

    if (needsUpdate) {
        m_attentionBtn->setText(needsUpdate->state == ExtensionStatus::State::NeedsUpdate
            ? QStringLiteral("%1 needs an update").arg(needsUpdate->name)
            : QStringLiteral("Update ready: %1").arg(needsUpdate->name));
        m_attentionBtn->setProperty("extensionId", needsUpdate->id);
        m_attentionBtn->show();
    } else if (needsApproval) {
        m_attentionBtn->setText(QStringLiteral("Approval needed: %1").arg(needsApproval->name));
        m_attentionBtn->setProperty("extensionId", needsApproval->id);
        m_attentionBtn->show();
    } else {
        m_attentionBtn->hide();
    }
}

void NavigationBar::scheduleThemeRefresh()
{
    if (m_themeRefreshScheduled) return;
    m_themeRefreshScheduled = true;
    QTimer::singleShot(0, this, [this] {
        m_themeRefreshScheduled = false;
        applyTheme();
    });
}

void NavigationBar::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::ThemeChange) {
        m_separatorColor = QColor();
        scheduleThemeRefresh();
    }
}

void NavigationBar::paintEvent(QPaintEvent *event)
{
    QWidget::paintEvent(event);
    QPainter p(this);
    p.setPen(m_separatorColor.isValid() ? m_separatorColor : palette().color(QPalette::Mid));
    p.drawLine(0, height() - 1, width(), height() - 1);
}

void NavigationBar::applyTheme()
{
    const QPalette pal = QApplication::palette(this);
    if (!m_separatorColor.isValid()) {
        m_separatorColor = panelSeparatorColor(this);
    }
    const QColor text = pal.color(QPalette::WindowText);
    QColor muted = text;
    muted.setAlphaF(0.72f);
    const QColor accent = pal.color(QPalette::Highlight);
    QColor hoverBg = text;
    hoverBg.setAlphaF(0.07f);
    QColor activeBg = accent;
    activeBg.setAlphaF(0.14f);

    const auto setBtnIcon = [&](QToolButton *btn, NavIconKind kind) {
        btn->setIcon(makeNavIcon(kind, btn->isChecked() ? accent : muted));
    };
    setBtnIcon(m_libraryBtn, NavIconKind::Library);
    setBtnIcon(m_queueBtn, NavIconKind::Queue);
    setBtnIcon(m_playlistsBtn, NavIconKind::Playlists);
    setBtnIcon(m_filesBtn, NavIconKind::Files);
    setBtnIcon(m_searchBtn, NavIconKind::Search);
    setBtnIcon(m_historyBtn, NavIconKind::History);
    setBtnIcon(m_extensionBtn, NavIconKind::Extension);

    const QString btnCss = QStringLiteral(
        "QToolButton {"
        "  border: none;"
        "  border-radius: 5px;"
        "  padding: 4px 10px;"
        "  color: %1;"
        "  background: transparent;"
        "  font-weight: 500;"
        "}"
        "QToolButton:hover {"
        "  background: %2;"
        "  color: %3;"
        "}"
        "QToolButton:checked {"
        "  background: %4;"
        "  color: %3;"
        "  font-weight: 600;"
        "}"
        "QToolButton::menu-button {"
        "  border: none;"
        "  subcontrol-origin: margin;"
        "  subcontrol-position: right center;"
        "  width: 16px;"
        "  border-top-right-radius: 5px;"
        "  border-bottom-right-radius: 5px;"
        "}"
        "QToolButton::menu-button:hover {"
        "  background: %2;"
        "}"
        "QToolButton::menu-indicator {"
        "  subcontrol-origin: padding;"
        "  subcontrol-position: right center;"
        "  right: 4px;"
        "}")
        .arg(muted.name(QColor::HexArgb),
             hoverBg.name(QColor::HexArgb),
             text.name(QColor::HexArgb),
             activeBg.name(QColor::HexArgb));

    for (auto *btn : {m_libraryBtn, m_queueBtn, m_playlistsBtn, m_filesBtn, m_searchBtn, m_historyBtn}) {
        btn->setStyleSheet(btnCss);
    }
    const QString extBtnCss = btnCss + QStringLiteral("QToolButton { padding: 4px 20px 4px 10px; }");
    m_extensionBtn->setStyleSheet(extBtnCss);

    QColor attBg = accent;
    attBg.setAlphaF(0.16f);
    m_attentionBtn->setStyleSheet(QStringLiteral(
        "QPushButton {"
        "  border: 1px solid %1;"
        "  border-radius: 11px;"
        "  padding: 2px 10px;"
        "  font-weight: 600;"
        "  color: %2;"
        "  background: %3;"
        "}"
        "QPushButton:hover {"
        "  background: %1;"
        "  color: %4;"
        "}")
        .arg(accent.name(QColor::HexRgb),
             text.name(QColor::HexRgb),
             attBg.name(QColor::HexArgb),
             pal.color(QPalette::HighlightedText).name(QColor::HexRgb)));
    update();
}
