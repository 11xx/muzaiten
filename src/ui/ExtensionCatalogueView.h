#pragma once

#include "extensions/ExtensionArtwork.h"

#include <QHash>
#include <QPointer>
#include <QWidget>

class CoreClient;
class ArtworkCache;
class QFrame;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QLayout;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QTableWidget;
class QTableWidgetItem;
class QToolButton;
class QVBoxLayout;

class ExtensionCatalogueView final : public QWidget {
    Q_OBJECT
public:
    explicit ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent = nullptr);
    ~ExtensionCatalogueView() override;
    void open(const ExtensionStatus &extension, const ExtensionDestination &destination);
    void setExtensions(const QVector<ExtensionStatus> &extensions);
    void leave();

signals:
    void backRequested();
    void accountsRequested(QString extension, QString account);
    void destinationRequested(QString extension, QString destination);
    void actionRequested(ExtensionCatalogue::ActionSelection selection, QString label,
                         QVector<ExtensionActionField> fields);
    void directActionRequested(ExtensionCatalogue::DirectActionSelection selection, QString description);
    void extensionActionRequested(QString extension, ExtensionAction action);

protected:
    void changeEvent(QEvent *event) override;

private:
    struct CoverTarget {
        QString title;
        QLabel *label = nullptr;
        QListWidget *list = nullptr;
        QListWidgetItem *row = nullptr;
        QTableWidget *table = nullptr;
        QTableWidgetItem *tableCell = nullptr;
    };
    struct Cover {
        ExtensionCatalogue::Artwork descriptor;
        ExtensionArtwork::Size size;
        QVector<CoverTarget> targets;
        bool requested = false;
    };
    struct CoverSurface {
        quint64 serial = 0;
        QVector<Cover> covers;
    };
    struct CoverJob {
        QUuid route;
        quint64 serial;
        bool detail;
        qsizetype index;
        std::optional<ExtensionArtwork::CacheKey> cacheKey;
    };

    bool eventFilter(QObject *object, QEvent *event) override;
    void applyTheme();
    void rebuildDestinationTabs();
    void rebuildAccountControls();
    void populateAccountMenu();
    void rebuildOverflowMenu();
    void watchCovers(QWidget *widget);
    void queueCovers();
    void loadCovers();
    void sendCover(QUuid route, quint64 token, QImage cached = {});
    void acceptCover(ExtensionArtwork::RouteImage update);
    void addCover(const ExtensionCatalogue::Item &item, ExtensionArtwork::Size size, CoverTarget target, bool detail);
    void setCover(const CoverTarget &target, ExtensionArtwork::Size size, const QIcon &icon);
    void coverLabel(QLayout *layout, const ExtensionCatalogue::Item &item, ExtensionArtwork::Size size, bool detail);

    void reopen();
    void requestPage(ExtensionCatalogue::Query query);
    void requestDetail(const ExtensionCatalogue::Item &item);
    void loadMoreDetailTracks();
    void accept(ExtensionCatalogue::Update update);
    void back();
    void controls();
    void displayPage(ExtensionCatalogue::Page page, const ExtensionCatalogue::Presentation &presentation);
    void displayDetail(quint64 serial, const ExtensionCatalogue::Item &item, const ExtensionCatalogue::Presentation &presentation,
                       const QVector<ExtensionCatalogue::Item> &detailItems, ExtensionCatalogue::Cursor detailNext,
                       std::optional<int> detailTotalCount, bool appendChunk);
    void render(QVBoxLayout *layout, const QVector<ExtensionCatalogue::Component> &components,
                const ExtensionCatalogue::Item *detail = nullptr);
    void collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid);
    void action(QLayout *layout, const ExtensionCatalogue::Component &component,
                const ExtensionCatalogue::Item *detail, bool primary = false);
    void triggerQuickPlay(const ExtensionCatalogue::Item &item, bool detail, const QString &actionOverride = {});
    void showItemContextMenu(const QPoint &globalPos, const QVector<ExtensionCatalogue::Item> &items, bool detail);
    void buildDetailTrackSection(const QVector<ExtensionCatalogue::Item> &initialItems);
    void appendDetailTrackRows(const QVector<ExtensionCatalogue::Item> &chunk);
    void updateDetailSelectionBar();
    void updateDetailFooter();
    void triggerDetailSelectedAction(const QString &actionKind);
    bool hasCatalogueAction(const QString &actionId) const;
    void clearPage();
    void clearDetail();

    QPointer<CoreClient> m_client;
    QPointer<ArtworkCache> m_cache;
    QUuid m_route;
    quint64 m_serial = 0;
    ExtensionCatalogue::Session m_session;
    CoverSurface m_pageCovers, m_detailCovers;
    QHash<quint64, CoverJob> m_coverJobs;
    quint64 m_coverToken = 0;
    bool m_coversScheduled = false;
    QString m_extension, m_extensionName, m_destination, m_account;
    QString m_accountLabel, m_accountHandle;
    QVector<ExtensionStatus> m_allExtensions;
    QVector<ExtensionDestination> m_destinations;
    QVector<ExtensionAction> m_actions;
    bool m_ready = false, m_opening = false;
    QPointer<QWidget> m_listFocus;
    ExtensionCatalogue::Query m_pageQuery;
    ExtensionCatalogue::Cursor m_next;
    QVector<ExtensionCatalogue::Item> m_items;
    int m_pageSectionCount = 1;

    // Detail state for chunked pagination & track selection
    QString m_requestedDetailTitle;
    std::optional<ExtensionCatalogue::Item> m_detailRoot;
    QVector<ExtensionCatalogue::Item> m_detailItems;
    ExtensionCatalogue::Cursor m_detailNext;
    std::optional<int> m_detailTotalCount;
    bool m_detailLoadingMore = false;
    QPointer<QLabel> m_detailHeroMeta;
    QPointer<QTableWidget> m_detailTable;
    QPointer<QWidget> m_detailSelectionBar;
    QPointer<QLabel> m_detailSelectionLabel;
    QPointer<QLabel> m_detailCountLabel;
    QPointer<QPushButton> m_detailLoadMoreBtn;

    QFrame *m_headerBar = nullptr;
    QLabel *m_title = nullptr;
    QWidget *m_destTabContainer = nullptr;
    QHBoxLayout *m_destTabLayout = nullptr;
    QLineEdit *m_search = nullptr;
    QPushButton *m_back = nullptr;
    QPushButton *m_browse = nullptr;
    QPushButton *m_find = nullptr;
    QPushButton *m_nextButton = nullptr;
    QPushButton *m_accounts = nullptr;
    QToolButton *m_accountSwitcher = nullptr;
    QToolButton *m_overflowBtn = nullptr;
    QStackedWidget *m_stack = nullptr;
    QWidget *m_page = nullptr;
    QWidget *m_detail = nullptr;
    QScrollArea *m_pageScroll = nullptr;
    QScrollArea *m_detailScroll = nullptr;
    QLabel *m_pageStatus = nullptr;
    QLabel *m_detailStatus = nullptr;
    QVBoxLayout *m_results = nullptr;
    QVBoxLayout *m_detailResults = nullptr;
    QColor m_separatorColor;
};
