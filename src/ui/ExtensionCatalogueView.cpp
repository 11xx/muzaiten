#include "ui/ExtensionCatalogueView.h"

#include "runtime/CoreClient.h"
#include "scanner/ArtworkCache.h"

#include <QAccessible>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLoggingCategory>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QStackedWidget>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <numeric>

using namespace Qt::StringLiterals;
using namespace ExtensionCatalogue;

namespace {
Q_LOGGING_CATEGORY(catalogueArtworkLog, "muzaiten.catalogue.artwork", QtWarningMsg)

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

QScrollArea *resultArea(QVBoxLayout *outer, QVBoxLayout *&layout)
{
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *content = new QWidget;
    layout = new QVBoxLayout(content);
    layout->setContentsMargins(0, 0, 0, 0);
    scroll->setWidget(content);
    outer->addWidget(scroll, 1);
    return scroll;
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

ExtensionCatalogueView::ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent)
    : QWidget(parent), m_client(client), m_cache(cache)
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
    auto *pageScroll = resultArea(page, m_results);
    m_stack->addWidget(m_page);

    auto *detail = new QVBoxLayout(m_detail = new QWidget);
    m_detailStatus = label();
    m_detailStatus->setObjectName(u"catalogueDetailStatus"_s);
    detail->addWidget(m_detailStatus);
    auto *detailScroll = resultArea(detail, m_detailResults);
    m_stack->addWidget(m_detail);
    for (auto *scroll : {pageScroll, detailScroll}) {
        watchCovers(scroll->viewport());
        connect(scroll->verticalScrollBar(), &QScrollBar::valueChanged, this, &ExtensionCatalogueView::queueCovers);
    }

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
    connect(client, &CoreClient::catalogueArtworkUpdated, this, &ExtensionCatalogueView::acceptCover);
    if (cache) connect(cache, &ArtworkCache::extensionRenditionReady, this, &ExtensionCatalogueView::sendCover);
}

ExtensionCatalogueView::~ExtensionCatalogueView() { leave(); }

void ExtensionCatalogueView::open(const ExtensionStatus &extension, const ExtensionDestination &destination)
{
    m_extension = extension.id;
    m_destination = destination.id;
    m_destinations = extension.destinations;
    m_actions = extension.actions;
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
    m_session = {};
    m_ready = false;
    m_opening = false;
    clearPage();
    clearDetail();
    m_stack->setCurrentWidget(m_page);
}

void ExtensionCatalogueView::clearPage()
{
    m_pageCovers = {};
    m_next = {};
    m_items.clear();
    m_listFocus.clear();
    clear(m_results);
}

void ExtensionCatalogueView::clearDetail()
{
    m_detailCovers = {};
    clear(m_detailResults);
}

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
    queueCovers();
}

void ExtensionCatalogueView::accept(Update update)
{
    if (update.route != m_route || (update.serial && update.serial != m_serial)) return;
    m_opening = false;
    const bool detail = m_stack->currentWidget() == m_detail;
    if (!update.reply.ok()) {
        if (!update.serial) {
            m_ready = false;
            m_session = {};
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
    m_session = result.session;
    m_account = result.session.connection.id;
    m_ready = true;
    if (auto *page = std::get_if<Page>(&result.content)) {
        m_pageCovers.serial = update.serial;
        displayPage(std::move(*page), result.presentation);
    } else {
        m_detailCovers.serial = update.serial;
        displayDetail(std::get<Item>(result.content), result.presentation);
    }
    controls();
    queueCovers();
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
        render(m_results, presentation.components);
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
    coverLabel(m_detailResults, item, ExtensionArtwork::Size::Detail, true);
    m_detailResults->addWidget(label(itemTitle(item), true));
    const auto artist = credits(item);
    const auto version = fact(item.fields.version);
    const auto released = fact(item.fields.released);
    const bool hasTrackMeta = item.kind == SubjectKind::Track || item.kind == SubjectKind::Recording
        || item.kind == SubjectKind::Release || item.kind == SubjectKind::ReleaseGroup;
    if (!artist.isEmpty() || hasTrackMeta)
        m_detailResults->addWidget(label(artist.isEmpty() ? u"Artist credit unavailable"_s : artist));
    if (!version.isEmpty())
        m_detailResults->addWidget(label(u"Version: %1"_s.arg(version)));
    if (!released.isEmpty())
        m_detailResults->addWidget(label(u"Released: %1"_s.arg(released)));
    if (presentation.mode == Presentation::Mode::Layout) render(m_detailResults, presentation.components, &item);
    m_detailResults->addStretch();
}

void ExtensionCatalogueView::render(QVBoxLayout *layout, const QVector<Component> &components, const Item *detail)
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
        case Header: {
            auto *header = new QHBoxLayout;
            layout->addLayout(header);
            if (component.subject && component.subject->cover) {
                const auto &subject = detail ? *detail : m_items.at(component.subject->row);
                coverLabel(header, subject, ExtensionArtwork::Size::Header, detail != nullptr);
            }
            auto *titles = new QVBoxLayout;
            titles->addWidget(label(component.text, true));
            if (!component.subtitle.isEmpty()) titles->addWidget(label(component.subtitle));
            header->addLayout(titles, 1);
            break;
        }
        case List: case Grid:
            // Detail already presents its single exact subject as native fields.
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
    for (const auto row : rows) {
        const auto &item = m_items.at(row);
        QStringList subtitle{kind(item.kind)};
        if (const auto artist = credits(item); !artist.isEmpty()) subtitle.prepend(artist);
        if (const auto version = fact(item.fields.version); !version.isEmpty()) subtitle.append(version);
        const auto title = itemTitle(item);
        auto *entry = new QListWidgetItem(title + u'\n' + subtitle.join(u" · "_s), list);
        entry->setData(Qt::UserRole, row);
        addCover(item, ExtensionArtwork::Size::Row, {.title = title, .list = list, .row = entry}, false);
    }
    list->setMinimumHeight(grid ? 120 : 80);
    list->setMaximumHeight(grid ? 320 : 360);
    layout->addWidget(list, 1);
    list->setCurrentRow(0);
    watchCovers(list->viewport());
    connect(list->verticalScrollBar(), &QScrollBar::valueChanged, this, &ExtensionCatalogueView::queueCovers);
    connect(list->horizontalScrollBar(), &QScrollBar::valueChanged, this, &ExtensionCatalogueView::queueCovers);
    connect(list, &QListWidget::itemActivated, this, [this](QListWidgetItem *entry) {
        requestDetail(m_items.at(entry->data(Qt::UserRole).toInt()));
    });
}

bool ExtensionCatalogueView::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Show || event->type() == QEvent::Resize) queueCovers();
    return QWidget::eventFilter(object, event);
}

void ExtensionCatalogueView::watchCovers(QWidget *widget)
{
    widget->installEventFilter(this);
}

void ExtensionCatalogueView::queueCovers()
{
    if (m_coversScheduled) return;
    m_coversScheduled = true;
    QTimer::singleShot(0, this, [this] {
        m_coversScheduled = false;
        loadCovers();
    });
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
                const auto bounds = target.list->visualItemRect(target.row);
                return target.list->viewport()->visibleRegion().intersects(bounds.adjusted(-48, -48, 48, 48));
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
        if (update.route != m_route) return;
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
    const QIcon icon(QPixmap::fromImage(std::move(image)));
    for (const auto &target : cover.targets) setCover(target, cover.size, icon);
}

void ExtensionCatalogueView::setCover(const CoverTarget &target, ExtensionArtwork::Size size, const QIcon &icon)
{
    const auto description = (icon.isNull() ? u"Artwork unavailable for %1"_s : u"Cover artwork for %1"_s).arg(target.title);
    const auto image = icon.isNull() ? style()->standardIcon(QStyle::SP_FileIcon) : icon;
    if (target.label) {
        const int side = icon.isNull() ? 48 : static_cast<int>(size);
        target.label->setPixmap(image.pixmap(side));
        target.label->setAccessibleName(description);
    } else {
        target.row->setIcon(image);
        target.row->setData(Qt::AccessibleDescriptionRole, description);
    }
}

void ExtensionCatalogueView::addCover(const Item &item, ExtensionArtwork::Size size, CoverTarget target, bool detail)
{
    setCover(target, size, {});
    if (!item.artwork || item.artwork->handle.isNull()) return;
    auto &covers = (detail ? m_detailCovers : m_pageCovers).covers;
    const auto &art = *item.artwork;
    const auto match = std::ranges::find_if(covers, [&](const auto &cover) {
        const auto &candidate = cover.descriptor;
        return cover.size == size && candidate.ref == art.ref && candidate.sha256 == art.sha256
            && candidate.width == art.width && candidate.height == art.height;
    });
    // Each native target keeps at most one fixed-size pixmap. A repeated
    // descriptor in the same navigation and rendition shares its pixels.
    if (match == covers.end()) covers.append({art, size, {std::move(target)}});
    else match->targets.append(std::move(target));
}

void ExtensionCatalogueView::coverLabel(QLayout *layout, const Item &item, ExtensionArtwork::Size size, bool detail)
{
    auto *cover = label();
    cover->setFixedSize(static_cast<int>(size), static_cast<int>(size));
    cover->setAlignment(Qt::AlignCenter);
    layout->addWidget(cover);
    addCover(item, size, {.title = itemTitle(item), .label = cover}, detail);
}

void ExtensionCatalogueView::action(QVBoxLayout *layout, const Component &component, const Item *detail)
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
        ActionSelection selection{m_route, serial, detail != nullptr, m_session, component.actionIndex, subject, 0};
        connect(button, &QPushButton::clicked, this,
            [this, selection, label = component.text, fields]() mutable {
                if (!m_client || !m_ready || m_route != selection.route || m_session != selection.session
                    || selection.detail != (m_stack->currentWidget() == m_detail)) return;
                selection.revision = m_client->snapshot().queue.revision;
                emit actionRequested(selection, label, fields);
            });
    } else {
        button->setEnabled(false);
        button->setToolTip(u"This action is unavailable in the catalogue."_s);
    }
}
