#pragma once

#include "extensions/ExtensionArtwork.h"

#include <QHash>
#include <QPointer>
#include <QSet>
#include <QWidget>
#include <functional>

class CoreClient;
class ArtworkCache;
class CatalogueTrackTable;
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
class QToolButton;
class QVBoxLayout;

class ExtensionCatalogueView final : public QWidget {
    Q_OBJECT
public:
    explicit ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent = nullptr);
    ~ExtensionCatalogueView() override;

    void setSettingsAccessors(std::function<QString(const QString &)> getter,
                              std::function<void(const QString &, const QString &)> setter);
    void setPlayingTrackPath(const QString &mediaPath);
    void open(const ExtensionStatus &extension, const ExtensionDestination &destination);
    void setExtensions(const QVector<ExtensionStatus> &extensions);
    void suspend();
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
        CatalogueTrackTable *trackTable = nullptr;
        int trackRow = -1;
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
    struct PageSectionEntry {
        QString key;
        QString title;
        bool isGrid = false;
        QPointer<QWidget> container;
        QPointer<QWidget> body;
        QPointer<QLabel> chevron;
    };
    struct CachedTab {
        QString key;
        QString extensionId;
        QUuid route;
        quint64 serial = 0;
        ExtensionCatalogue::Session session;
        ExtensionCatalogue::Query pageQuery;
        ExtensionCatalogue::Page page;
        ExtensionCatalogue::Presentation presentation;
        int scrollY = 0;
        qint64 lastInteractionMs = 0;
    };
    struct DestTabConfig {
        QStringList order;
        QSet<QString> hidden;
    };

    bool eventFilter(QObject *object, QEvent *event) override;
    void applyTheme();
    void touchInteraction();
    void loadPreferences();
    void saveTableSettings(const QString &json);
    void saveZoomSettings();
    void saveFoldedSections();
    void saveHiddenSections();
    void saveDestTabConfigs();
    QString pagePrefsKey() const;
    QString tabCacheKey(const QString &extensionId, const QString &destinationId) const;
    void saveCurrentTabToCache();
    void evictCachedTabsForExtension(const QString &extensionId);
    void evictCachedTabByKey(const QString &key);
    void pruneExpiredCachedTabs();
    void clearAllCachedTabs();
    void closeActiveRoute();

    void rebuildDestinationTabs();
    void openCustomizeDestTabsDialog();
    void openCustomizeShelvesDialog();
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

    void reopen(bool forceRefresh = false);
    void requestPage(ExtensionCatalogue::Query query, bool appendChunk = false);
    void loadMoreLikedTracks();
    void requestDetail(const ExtensionCatalogue::Item &item);
    void loadMoreDetailTracks();
    void accept(ExtensionCatalogue::Update update);
    void back();
    void controls();
    void displayPage(ExtensionCatalogue::Page page, const ExtensionCatalogue::Presentation &presentation,
                     bool appendChunk = false);
    void rerenderCurrentPage();
    void updateVerticalSectionStretches();
    void toggleSectionFolded(const QString &sectionKey);
    void hideSection(const QString &sectionKey);
    void applyZoomToActiveLists();
    void syncTableSettingsFrom(CatalogueTrackTable *source);
    void displayDetail(quint64 serial, const ExtensionCatalogue::Item &item, const ExtensionCatalogue::Presentation &presentation,
                       const QVector<ExtensionCatalogue::Item> &detailItems, ExtensionCatalogue::Cursor detailNext,
                       std::optional<int> detailTotalCount, bool appendChunk);
    void render(QVBoxLayout *layout, const QVector<ExtensionCatalogue::Component> &components,
                const ExtensionCatalogue::Item *detail = nullptr);
    QWidget *buildCollectionWidget(const QVector<int> &rows, bool grid, bool stretchable);
    QWidget *buildTrackTableSection(const QVector<int> &rows, bool stretchable);
    QWidget *buildListSection(const QVector<int> &rows, bool grid, bool stretchable);
    void collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid);
    void action(QLayout *layout, const ExtensionCatalogue::Component &component,
                const ExtensionCatalogue::Item *detail, bool primary = false);
    void triggerQuickPlay(const ExtensionCatalogue::Item &item, bool detail, const QString &actionOverride = {});
    void triggerDetailTrackPlay(int row);
    void triggerLikedTrackPlay(int sourceIndex);
    void showItemContextMenu(const QPoint &globalPos, const QVector<ExtensionCatalogue::Item> &items,
                             bool detail, int singleSourceIndex = -1);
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
    std::function<QString(const QString &)> m_getSetting;
    std::function<void(const QString &, const QString &)> m_setSetting;
    bool m_prefsLoaded = false;

    QUuid m_route;
    quint64 m_serial = 0;
    ExtensionCatalogue::Session m_session;
    CoverSurface m_pageCovers, m_detailCovers;
    QHash<quint64, CoverJob> m_coverJobs;
    quint64 m_coverToken = 0;
    bool m_coversScheduled = false;
    QString m_extension, m_extensionName, m_destination, m_account;
    QString m_accountLabel, m_accountHandle, m_accountSignature;
    QString m_playingMediaKey;
    QVector<ExtensionStatus> m_allExtensions;
    QVector<ExtensionDestination> m_destinations;
    QVector<ExtensionAction> m_actions;
    bool m_ready = false, m_opening = false, m_pageLoading = false, m_pageAppending = false;
    QPointer<QWidget> m_listFocus;
    ExtensionCatalogue::Query m_pageQuery;
    ExtensionCatalogue::Cursor m_next;
    QVector<ExtensionCatalogue::Item> m_items;
    ExtensionCatalogue::Page m_lastPage;
    ExtensionCatalogue::Presentation m_lastPresentation;
    bool m_hasRenderedPage = false;
    int m_pageSectionCount = 1;
    bool m_pageVerticalOnly = false;
    qint64 m_activeLastInteractionMs = 0;

    // Active widgets for zoom/sync/folding/append
    QVector<PageSectionEntry> m_pageSections;
    QVector<QPair<QString, QString>> m_discoveredPageShelves;
    QPointer<QWidget> m_pageTrailingSpacer;
    QVector<QPointer<CatalogueTrackTable>> m_pageTrackTables;
    QPointer<CatalogueTrackTable> m_likedTrackTable;
    QVector<QPointer<QListWidget>> m_pageListWidgets;

    // Persisted preferences
    QString m_tableSettingsJson;
    int m_gridCoverSide = 152;
    int m_listRowHeight = 48;
    QHash<QString, QSet<QString>> m_foldedSectionsByPage;
    QHash<QString, QSet<QString>> m_hiddenSectionsByPage;
    QHash<QString, DestTabConfig> m_destTabConfigs;

    // In-memory LRU tab cache with sliding-window idle TTL
    QVector<CachedTab> m_tabCache;

    // Detail state for chunked pagination & track selection
    QString m_requestedDetailTitle;
    std::optional<ExtensionCatalogue::Item> m_detailRoot;
    QVector<ExtensionCatalogue::Item> m_detailItems;
    ExtensionCatalogue::Cursor m_detailNext;
    std::optional<int> m_detailTotalCount;
    bool m_detailLoadingMore = false;
    QPointer<QLabel> m_detailHeroMeta;
    QPointer<CatalogueTrackTable> m_detailTable;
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
