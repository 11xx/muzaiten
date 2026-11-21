#pragma once

#include "extensions/ExtensionArtwork.h"

#include <QHash>
#include <QPointer>
#include <QWidget>

class CoreClient;
class ArtworkCache;
class QLabel;
class QLineEdit;
class QLayout;
class QListWidget;
class QListWidgetItem;
class QPushButton;
class QStackedWidget;
class QVBoxLayout;

class ExtensionCatalogueView final : public QWidget {
    Q_OBJECT
public:
    explicit ExtensionCatalogueView(CoreClient *client, ArtworkCache *cache, QWidget *parent = nullptr);
    ~ExtensionCatalogueView() override;
    void open(const ExtensionStatus &extension, const ExtensionDestination &destination);
    void leave();

signals:
    void backRequested();
    void accountsRequested(QString extension, QString account);
    void destinationRequested(QString extension, QString destination);
    void actionRequested(ExtensionCatalogue::ActionSelection selection, QString label,
                         QVector<ExtensionActionField> fields);

private:
    struct CoverTarget {
        QString title;
        QLabel *label = nullptr;
        QListWidget *list = nullptr;
        QListWidgetItem *row = nullptr;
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
    void accept(ExtensionCatalogue::Update update);
    void back();
    void controls();
    void displayPage(ExtensionCatalogue::Page page, const ExtensionCatalogue::Presentation &presentation);
    void displayDetail(const ExtensionCatalogue::Item &item, const ExtensionCatalogue::Presentation &presentation);
    void render(QVBoxLayout *layout, const QVector<ExtensionCatalogue::Component> &components,
                const ExtensionCatalogue::Item *detail = nullptr);
    void collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid);
    void action(QVBoxLayout *layout, const ExtensionCatalogue::Component &component,
                const ExtensionCatalogue::Item *detail);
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
    QString m_extension, m_destination, m_account;
    QVector<ExtensionDestination> m_destinations;
    QVector<ExtensionAction> m_actions;
    bool m_ready = false, m_opening = false;
    QPointer<QWidget> m_listFocus;
    ExtensionCatalogue::Query m_pageQuery;
    ExtensionCatalogue::Cursor m_next;
    QVector<ExtensionCatalogue::Item> m_items;
    QLabel *m_title, *m_pageStatus, *m_detailStatus;
    QLineEdit *m_search;
    QPushButton *m_back, *m_browse, *m_find, *m_nextButton, *m_accounts;
    QStackedWidget *m_stack;
    QWidget *m_page, *m_detail;
    QVBoxLayout *m_results, *m_detailResults;
};
