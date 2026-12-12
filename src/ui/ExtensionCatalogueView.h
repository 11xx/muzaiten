#pragma once

#include "core/Track.h"
#include "extensions/ExtensionArtwork.h"
#include "scanner/ArtworkImage.h"

#include <QHash>
#include <QPair>
#include <QPixmap>
#include <QPointer>
#include <QSet>
#include <QWidget>
#include <functional>
#include <utility>

class CoreClient;
class ArtworkCache;
class ServiceRoutingTable;
class CatalogueTrackTable;
struct CatalogueTrackRow;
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
class QTimer;
class QToolButton;
class QVBoxLayout;
class SmoothScrollDriver;

class ExtensionCatalogueView final : public QWidget {
    Q_OBJECT
    friend class ExtensionDestinationTest;
    friend class ExtensionCatalogueTest;
public:
    explicit ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent = nullptr);
    ~ExtensionCatalogueView() override;

    void setSettingsAccessors(std::function<QString(const QString &)> getter,
                              std::function<void(const QString &, const QString &)> setter);
    void setRatingLookup(std::function<QHash<QString, std::pair<int, QString>>(const QVector<Track> &tracks)> lookup);
    void updateTrackRating(const QString &mediaPath, const QString &recordingSubject,
                           int rating0To100, bool hasUserRating, const QString &ownerKey = {});
    void setPlayingTrackPath(const QString &mediaPath);
    void open(const ExtensionStatus &extension, const ExtensionDestination &destination);
    void resumeOrOpen(const ExtensionStatus &extension, const ExtensionDestination &fallbackDestination);
    void openItemDetail(const ExtensionStatus &extension, ExtensionCatalogue::SubjectKind kind,
                        const QString &itemKey, const QString &displayTitle = {}, const QString &accountPin = {});
    static ExtensionCatalogue::Reference detailReferenceForItem(
        const ExtensionStatus &extension, const ServiceRoutingTable *routing,
        ExtensionCatalogue::SubjectKind kind, const QString &itemKey,
        bool *hasDeclaredServiceOut = nullptr);
    const QString &activeExtensionId() const { return m_extension; }
    const QString &activeDestinationId() const { return m_destination; }
    bool pageFailed() const { return m_pageFailed && !m_opening && !m_pageLoading; }
    bool pageReady() const { return !m_suspended && m_ready && !m_opening && !m_pageLoading && m_hasRenderedPage; }
    void refreshTheme();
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
    void trackRatingChanged(const Track &track, int rating0To100);
    void startExtensionRadioRequested(const QString &extensionId, const Track &seedTrack);
    void personalMenuRequested(class QMenu &menu, const Track &track);

protected:
    void changeEvent(QEvent *event) override;

private:
    struct CoverTarget {
        QString title;
        QString mediaPath;
        QString albumKey = {};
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
        bool folded = false;
        int rowCount = 0;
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
        QHash<QPair<QUuid, int>, QPixmap> resolvedCovers;
        int scrollY = 0;
        qint64 lastInteractionMs = 0;
    };
    struct DestTabConfig {
        QStringList order;
        QSet<QString> hidden;
    };
    struct DetailHistoryEntry {
        ExtensionCatalogue::Reference ref;
        ExtensionCatalogue::SubjectKind kind = ExtensionCatalogue::SubjectKind::Playlist;
        QString title;
        bool preserveService = true;
        QString accountPin = {};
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
    bool saveCurrentTabToCache();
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
    void queueCovers(bool deferred = false);
    void loadCovers();
    void sendCover(QUuid route, quint64 token, ArtworkImage cached = {});
    void acceptCover(ExtensionArtwork::RouteImage update);
    void addCover(const ExtensionCatalogue::Item &item, ExtensionArtwork::Size size, CoverTarget target, bool detail);
    void setCover(const CoverTarget &target, ExtensionArtwork::Size size, const QIcon &icon);
    void coverLabel(QLayout *layout, const ExtensionCatalogue::Item &item, ExtensionArtwork::Size size,
                    bool detail, int displaySide = 0);

    void reopen(bool forceRefresh = false);
    void requestPage(ExtensionCatalogue::Query query, bool appendChunk = false);
    void loadMoreLikedTracks();
    void requestDetail(const ExtensionCatalogue::Item &item);
    void requestDetailRef(const ExtensionCatalogue::Reference &ref, ExtensionCatalogue::SubjectKind kind,
                          const QString &title, bool pushHistory = true, const QString &accountPin = {});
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
                       std::optional<int> detailTotalCount, bool detailDynamic, bool appendChunk);
    CatalogueTrackRow buildTrackRow(int sourceIndex, const ExtensionCatalogue::Item &item, bool useTrackNumber,
                                    const QHash<QString, std::pair<int, QString>> &ratings) const;
    QHash<QString, std::pair<int, QString>> lookupRatingsForItems(const QVector<ExtensionCatalogue::Item> &items,
                                                                  const QVector<int> &rows = {}) const;
    Track trackFromCatalogueItem(const ExtensionCatalogue::Item &item) const;
    void updateLikedFooter();
    void render(QVBoxLayout *layout, const QVector<ExtensionCatalogue::Component> &components,
                const ExtensionCatalogue::Item *detail = nullptr);
    QWidget *buildCollectionWidget(const QVector<int> &rows, bool grid, bool stretchable);
    QWidget *buildTrackTableSection(const QVector<int> &rows, bool stretchable);
    QWidget *buildListSection(const QVector<int> &rows, bool grid, bool stretchable);
    QWidget *buildDetailShelfTrackTable(const QVector<int> &rows);
    QWidget *buildDetailShelfCarousel(const QVector<int> &rows);
    void collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid);
    void action(QLayout *layout, const ExtensionCatalogue::Component &component,
                const ExtensionCatalogue::Item *detail, bool primary = false,
                const QString &labelOverride = {});
    void addComponentActionToMenu(QMenu *menu, const ExtensionCatalogue::Component &component,
                                  const ExtensionCatalogue::Item *detail);
    void appendGoToNavigationActions(QMenu *menu, const ExtensionCatalogue::Item &item,
                                     bool excludeCurrentDetail);
    struct IndexedItem {
        std::optional<qsizetype> row;
        ExtensionCatalogue::Item item;
    };
    struct SelectionSource {
        QUuid route;
        quint64 serial = 0;
        quint64 generation = 0;
        bool detail = false;
        ExtensionCatalogue::Session session;
    };
    SelectionSource currentSelectionSource(bool detail) const;
    bool isCurrentSelectionSource(const SelectionSource &source, bool allowAppendSerial = false) const;
    void emitStaleDirectAction(const SelectionSource &source, const QVector<IndexedItem> &items,
                               const QString &action, const QString &description);
    void triggerQuickPlay(const ExtensionCatalogue::Item &item, bool detail,
                          std::optional<qsizetype> row, const QString &actionOverride = {},
                          std::optional<SelectionSource> expectedSource = {}, bool allowAppendSerial = false);
    void triggerDetailTrackPlay(int row, std::optional<SelectionSource> expectedSource = {},
                                std::optional<IndexedItem> expectedEntry = {}, bool allowAppendSerial = false);
    void triggerLikedTrackPlay(int sourceIndex, std::optional<SelectionSource> expectedSource = {},
                               std::optional<IndexedItem> expectedEntry = {});
    void showItemContextMenu(const QPoint &globalPos, const QVector<IndexedItem> &items,
                             bool detail, int singleSourceIndex = -1);
    void buildDetailTrackSection(const QVector<ExtensionCatalogue::Item> &initialItems);
    void appendDetailTrackRows(const QVector<ExtensionCatalogue::Item> &chunk);
    bool shouldAutoPaginateDetail() const;
    void updateDetailFooter();
    bool hasCatalogueAction(const QString &actionId) const;
    void clearPage();
    void clearDetail();

    QPointer<CoreClient> m_client;
    QPointer<ArtworkCache> m_cache;
    std::function<QString(const QString &)> m_getSetting;
    std::function<void(const QString &, const QString &)> m_setSetting;
    std::function<QHash<QString, std::pair<int, QString>>(const QVector<Track> &)> m_ratingLookup;
    bool m_prefsLoaded = false;

    QUuid m_route;
    quint64 m_serial = 0;
    quint64 m_pageGeneration = 0;
    quint64 m_detailRootGeneration = 0;
    ExtensionCatalogue::Session m_session;
    CoverSurface m_pageCovers, m_detailCovers;
    QHash<QPair<QUuid, int>, QPixmap> m_pageResolvedCovers;
    QHash<quint64, CoverJob> m_coverJobs;
    quint64 m_coverToken = 0;
    QTimer *m_coverTimer = nullptr;
    bool m_coverTimerImmediate = false;
    QString m_extension, m_extensionName, m_destination, m_account;
    QString m_accountLabel, m_accountHandle, m_accountSignature;
    QString m_playingMediaKey;
    QVector<ExtensionStatus> m_allExtensions;
    QVector<ExtensionDestination> m_destinations;
    QVector<ExtensionAction> m_actions;
    bool m_ready = false, m_opening = false, m_pageLoading = false, m_pageAppending = false;
    bool m_detailLoading = false;
    bool m_suspended = false;
    bool m_routeStaleOnResume = false;
    bool m_refreshingTheme = false;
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
    QPointer<QLabel> m_likedCountLabel;
    QPointer<QPushButton> m_likedLoadMoreBtn;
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

    // Detail state for chunked pagination, multi-shelf artist pages, scrollable hero, and Back history
    QString m_requestedDetailTitle;
    QString m_detailAccountPin;
    std::optional<ExtensionCatalogue::Item> m_detailRoot;
    QVector<ExtensionCatalogue::Item> m_detailItems;
    ExtensionCatalogue::Cursor m_detailNext;
    std::optional<int> m_detailTotalCount;
    QString m_pageCollectionKind, m_detailCollectionKind;
    bool m_detailDynamic = false;
    bool m_detailLoadingMore = false;
    bool m_pageFailed = false;
    bool m_detailLoadFailed = false;
    QVector<DetailHistoryEntry> m_detailHistory;
    std::optional<DetailHistoryEntry> m_pendingDetailOpen;
    std::optional<DetailHistoryEntry> m_rememberedDetail;
    QString m_rememberedSearchQuery;
    QString m_pendingSearchQuery;
    QPointer<QLabel> m_detailHeroMeta;
    QPointer<QWidget> m_detailHeroClip;
    QPointer<SmoothScrollDriver> m_detailUnifiedScroller;
    QPointer<CatalogueTrackTable> m_detailTable;
    QVector<QPointer<CatalogueTrackTable>> m_detailTrackTables;
    QVector<QPointer<QListWidget>> m_detailListWidgets;
    QPointer<QWidget> m_detailFooterWidget;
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
