#include "ui/ExtensionCatalogueView.h"

#include "runtime/CoreClient.h"

#include <QAccessible>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyle>
#include <QVBoxLayout>
#include <algorithm>
#include <numeric>

using namespace Qt::StringLiterals;
using namespace ExtensionCatalogue;

namespace {
QLabel *label(QString text = {}, bool heading = false)
{
    auto *widget = new QLabel;
    widget->setTextFormat(Qt::PlainText);
    widget->setWordWrap(true);
    widget->setText(std::move(text));
    if (heading) {
        auto font = widget->font();
        font.setBold(true);
        font.setPointSizeF(font.pointSizeF() * 1.18);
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
    return text;
}

QString kind(SubjectKind subject)
{
    using enum SubjectKind;
    switch (subject) {
    case Track: return u"Track"_s;
    case Recording: return u"Recording"_s;
    case Release: return u"Release"_s;
    case ReleaseGroup: return u"Release group"_s;
    case Artist: return u"Artist"_s;
    case Work: return u"Work"_s;
    case Playlist: return u"Playlist"_s;
    case Genre: return u"Genre"_s;
    case Link: return u"Link"_s;
    }
    Q_UNREACHABLE_RETURN(QString());
}

QString failure(const QString &code)
{
    if (code == u"needs_sign_in"_s) return u"Sign-in required. Open Accounts and activity to connect or sign in."_s;
    if (code == u"stale_connection"_s) return u"Connection changed or disconnected. Open Accounts and activity for its status."_s;
    if (code == u"degraded"_s || code == u"upstream_unavailable"_s || code == u"storage_unavailable"_s)
        return u"The catalogue service is temporarily degraded."_s;
    if (code == u"capability_denied"_s) return u"Catalogue access requires an enabled and approved extension."_s;
    if (code == u"extension_unavailable"_s || code == u"unavailable"_s || code == u"extension_exited"_s)
        return u"The catalogue service is unavailable."_s;
    if (code == u"unknown_item"_s) return u"The selected item is unavailable."_s;
    return u"The catalogue request was refused or could not be completed."_s;
}

QVBoxLayout *resultArea(QVBoxLayout *outer)
{
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget;
    auto *layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);
    scroll->setWidget(content);
    outer->addWidget(scroll, 1);
    return layout;
}

void clear(QLayout *layout)
{
    while (auto *item = layout->takeAt(0)) {
        if (auto *widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        if (auto *child = item->layout()) clear(child);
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

const auto fallbackMessage = u"This layout is unavailable. Showing standard catalogue details."_s;
}

ExtensionCatalogueView::ExtensionCatalogueView(CoreClient *client, QWidget *parent)
    : QWidget(parent), m_client(client)
{
    setObjectName(u"extensionCatalogue"_s);
    auto *outer = new QVBoxLayout(this);
    auto *toolbar = new QHBoxLayout;
    m_back = new QPushButton(u"&Back"_s);
    m_back->setObjectName(u"catalogueBack"_s);
    m_accounts = new QPushButton(u"&Accounts and activity…"_s);
    toolbar->addWidget(m_back);
    toolbar->addStretch();
    toolbar->addWidget(m_accounts);
    outer->addLayout(toolbar);
    m_title = label({}, true);
    outer->addWidget(m_title);

    auto *searchBar = new QHBoxLayout;
    m_browse = new QPushButton(u"B&rowse"_s);
    m_search = new QLineEdit;
    m_search->setObjectName(u"catalogueSearch"_s);
    m_search->setAccessibleName(u"Catalogue search"_s);
    m_search->setPlaceholderText(u"Search this catalogue"_s);
    m_search->setMaxLength(1024);
    m_find = new QPushButton(u"&Search"_s);
    m_nextButton = new QPushButton(u"&Next page"_s);
    m_nextButton->setObjectName(u"catalogueNext"_s);
    searchBar->addWidget(m_browse);
    searchBar->addWidget(m_search, 1);
    searchBar->addWidget(m_find);
    searchBar->addWidget(m_nextButton);
    outer->addLayout(searchBar);

    m_stack = new QStackedWidget;
    outer->addWidget(m_stack, 1);
    auto *page = new QVBoxLayout(m_page = new QWidget);
    m_pageStatus = label();
    m_pageStatus->setObjectName(u"cataloguePageStatus"_s);
    page->addWidget(m_pageStatus);
    m_results = resultArea(page);
    m_stack->addWidget(m_page);

    auto *detail = new QVBoxLayout(m_detail = new QWidget);
    m_detailStatus = label();
    m_detailStatus->setObjectName(u"catalogueDetailStatus"_s);
    detail->addWidget(m_detailStatus);
    m_detailResults = resultArea(detail);
    m_stack->addWidget(m_detail);

    connect(m_back, &QPushButton::clicked, this, &ExtensionCatalogueView::back);
    new QShortcut(QKeySequence(Qt::Key_Escape), this, this, &ExtensionCatalogueView::back, Qt::WidgetWithChildrenShortcut);
    new QShortcut(QKeySequence(Qt::AltModifier | Qt::Key_Left), this, this, &ExtensionCatalogueView::back, Qt::WidgetWithChildrenShortcut);
    connect(m_accounts, &QPushButton::clicked, this, [this] { emit accountsRequested(m_extension, m_account); });
    connect(m_browse, &QPushButton::clicked, this, [this] {
        m_search->clear();
        if (!m_ready) reopen();
        else requestPage(Browse{m_destination, {}});
    });
    const auto search = [this] {
        const auto query = m_search->text().trimmed();
        if (m_ready && !query.isEmpty()) requestPage(ExtensionCatalogue::Search{query, {}});
    };
    connect(m_search, &QLineEdit::returnPressed, this, search);
    connect(m_find, &QPushButton::clicked, this, search);
    connect(m_search, &QLineEdit::textChanged, this, &ExtensionCatalogueView::controls);
    connect(m_nextButton, &QPushButton::clicked, this, [this] {
        if (m_next.isNull()) return;
        auto query = m_pageQuery;
        if (auto *browse = std::get_if<Browse>(&query)) browse->cursor = m_next;
        if (auto *searchPage = std::get_if<ExtensionCatalogue::Search>(&query)) searchPage->cursor = m_next;
        requestPage(std::move(query));
    });
    connect(client, &CoreClient::catalogueUpdated, this, &ExtensionCatalogueView::accept);
}

ExtensionCatalogueView::~ExtensionCatalogueView() { leave(); }

void ExtensionCatalogueView::open(const ExtensionStatus &extension, const ExtensionDestination &destination)
{
    m_extension = extension.id;
    m_destination = destination.id;
    m_destinations = extension.destinations;
    m_account.clear();
    m_title->setText(u"%1: %2"_s.arg(extension.name, destination.label));
    m_search->clear();
    reopen();
    m_back->setFocus(Qt::OtherFocusReason);
}

void ExtensionCatalogueView::reopen()
{
    leave();
    m_route = QUuid::createUuid();
    m_opening = true;
    m_pageQuery = Browse{m_destination, {}};
    setStatus(m_pageStatus, u"Loading catalogue…"_s);
    controls();
    if (m_client) m_client->openCatalogue(m_route, ++m_serial, m_extension, m_destination);
}

void ExtensionCatalogueView::leave()
{
    if (m_route.isNull()) return;
    if (m_client) m_client->closeCatalogue(m_route);
    m_route = {};
    m_ready = false;
    m_opening = false;
    clearPage();
    clearDetail();
    m_stack->setCurrentWidget(m_page);
}

void ExtensionCatalogueView::clearPage()
{
    m_next = {};
    m_items.clear();
    m_listFocus.clear();
    clear(m_results);
}

void ExtensionCatalogueView::clearDetail() { clear(m_detailResults); }

void ExtensionCatalogueView::controls()
{
    const bool list = m_stack->currentWidget() == m_page;
    m_browse->setEnabled(list && !m_opening);
    m_search->setEnabled(m_ready);
    m_find->setEnabled(m_ready && !m_search->text().trimmed().isEmpty());
    m_nextButton->setEnabled(list && !m_next.isNull());
}

void ExtensionCatalogueView::requestPage(Query query)
{
    if (!m_ready || !m_client) return;
    clearPage();
    clearDetail();
    m_stack->setCurrentWidget(m_page);
    setStatus(m_pageStatus, u"Loading results…"_s);
    m_pageQuery = query;
    controls();
    m_client->queryCatalogue(m_route, ++m_serial, std::move(query));
}

void ExtensionCatalogueView::requestDetail(const Item &item)
{
    if (!m_ready || !m_client || m_stack->currentWidget() != m_page) return;
    m_listFocus = focusWidget();
    clearDetail();
    m_stack->setCurrentWidget(m_detail);
    setStatus(m_detailStatus, u"Loading item…"_s);
    controls();
    m_back->setFocus(Qt::OtherFocusReason);
    m_client->queryCatalogue(m_route, ++m_serial, Detail{item.source.ref, item.kind});
}

void ExtensionCatalogueView::back()
{
    if (m_stack->currentWidget() == m_page) { emit backRequested(); return; }
    ++m_serial;
    if (m_client) m_client->closeCatalogueDetail(m_route);
    clearDetail();
    m_stack->setCurrentWidget(m_page);
    controls();
    if (m_listFocus) m_listFocus->setFocus(Qt::OtherFocusReason);
}

void ExtensionCatalogueView::accept(Update update)
{
    if (update.route != m_route || (update.serial && update.serial != m_serial)) return;
    m_opening = false;
    const bool detail = m_stack->currentWidget() == m_detail;
    if (!update.reply.ok()) {
        if (!update.serial) {
            m_ready = false;
            clearPage();
            clearDetail();
            m_stack->setCurrentWidget(m_page);
            m_back->setFocus(Qt::OtherFocusReason);
        }
        setStatus(detail && update.serial ? m_detailStatus : m_pageStatus, failure(update.reply.error.code));
        controls();
        return;
    }
    auto result = std::move(*update.reply.value);
    m_account = result.session.connection.id;
    m_ready = true;
    if (auto *page = std::get_if<Page>(&result.content)) displayPage(std::move(*page), result.presentation);
    else displayDetail(std::get<Item>(result.content), result.presentation);
    controls();
}

void ExtensionCatalogueView::displayPage(Page page, const Presentation &presentation)
{
    m_items = std::move(page.items);
    m_next = page.next;
    const qsizetype count = m_items.size();
    const auto summary = count == 0 ? u"No catalogue results."_s : count == 1
        ? u"1 result on this page"_s : u"%1 results on this page"_s.arg(count);
    setStatus(m_pageStatus, presentation.mode == Presentation::Mode::Fallback ? fallbackMessage : summary);
    if (presentation.mode == Presentation::Mode::Layout) {
        render(m_results, presentation.components, false);
    } else if (count) {
        QVector<int> rows(count);
        std::iota(rows.begin(), rows.end(), 0);
        collection(m_results, rows, false);
    }
    m_results->addStretch();
}

void ExtensionCatalogueView::displayDetail(const Item &item, const Presentation &presentation)
{
    setStatus(m_detailStatus, presentation.mode == Presentation::Mode::Fallback ? fallbackMessage : kind(item.kind));
    auto *cover = label();
    cover->setAccessibleName(u"Artwork placeholder"_s);
    cover->setPixmap(style()->standardIcon(QStyle::SP_FileIcon).pixmap(48));
    m_detailResults->addWidget(cover);
    m_detailResults->addWidget(label(itemTitle(item), true));
    const auto artist = credits(item);
    const auto version = fact(item.fields.version);
    const auto released = fact(item.fields.released);
    m_detailResults->addWidget(label(artist.isEmpty() ? u"Artist credit unavailable"_s : artist));
    m_detailResults->addWidget(label(version.isEmpty() ? u"Version unavailable"_s : u"Version: %1"_s.arg(version)));
    m_detailResults->addWidget(label(released.isEmpty() ? u"Release date unavailable"_s : u"Released: %1"_s.arg(released)));
    if (presentation.mode == Presentation::Mode::Layout) render(m_detailResults, presentation.components, true);
    m_detailResults->addStretch();
}

void ExtensionCatalogueView::render(QVBoxLayout *layout, const QVector<Component> &components, bool detail)
{
    using enum Component::Kind;
    for (const auto &component : components) {
        switch (component.kind) {
        case Group: {
            auto *group = new QVBoxLayout;
            layout->addLayout(group);
            render(group, component.children, detail);
            break;
        }
        case Heading: case Text:
            layout->addWidget(label(component.text, component.kind == Heading));
            break;
        case List: case Grid:
            // Detail already presents its single exact subject as native fields.
            if (!detail && !component.rows.isEmpty()) collection(layout, component.rows, component.kind == Grid);
            break;
        case Action:
            action(layout, component);
            break;
        }
    }
}

void ExtensionCatalogueView::collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid)
{
    auto *list = new QListWidget;
    list->setObjectName(u"catalogueResults"_s);
    list->setAccessibleName(u"Catalogue results"_s);
    list->setIconSize(QSize(32, 32));
    list->setWordWrap(true);
    list->setMovement(QListView::Static);
    list->setResizeMode(QListView::Adjust);
    if (grid) {
        list->setViewMode(QListView::IconMode);
        list->setGridSize(QSize(200, 104));
    }
    const QIcon placeholder = style()->standardIcon(QStyle::SP_FileIcon);
    for (const auto row : rows) {
        const auto &item = m_items.at(row);
        QStringList subtitle{kind(item.kind)};
        if (const auto artist = credits(item); !artist.isEmpty()) subtitle.prepend(artist);
        if (const auto version = fact(item.fields.version); !version.isEmpty()) subtitle.append(version);
        auto *entry = new QListWidgetItem(placeholder, itemTitle(item) + u'\n' + subtitle.join(u" · "_s), list);
        entry->setData(Qt::UserRole, row);
    }
    list->setMinimumHeight(grid ? 120 : 80);
    list->setMaximumHeight(grid ? 320 : 360);
    layout->addWidget(list, 1);
    list->setCurrentRow(0);
    connect(list, &QListWidget::itemActivated, this, [this](QListWidgetItem *entry) {
        requestDetail(m_items.at(entry->data(Qt::UserRole).toInt()));
    });
}

void ExtensionCatalogueView::action(QVBoxLayout *layout, const Component &component)
{
    using enum Component::Action;
    auto text = component.text;
    auto *button = new QPushButton(text.replace(u'&', u"&&"_s));
    layout->addWidget(button, 0, Qt::AlignLeft);
    const auto target = component.target;
    if (component.action == Search) {
        connect(button, &QPushButton::clicked, this, [this, target] {
            m_search->setText(target);
            requestPage(ExtensionCatalogue::Search{target, {}});
        });
    } else if (component.action == OpenDestination && std::ranges::any_of(m_destinations, [&](const auto &destination) {
        return destination.id == target;
    })) {
        connect(button, &QPushButton::clicked, this, [this, target] { emit destinationRequested(m_extension, target); });
    } else {
        button->setEnabled(false);
        button->setToolTip(u"This action is unavailable in the catalogue."_s);
    }
}
