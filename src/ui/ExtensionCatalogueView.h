#pragma once

#include "extensions/ExtensionCatalogue.h"

#include <QPointer>
#include <QWidget>

class CoreClient;
class QLabel;
class QLineEdit;
class QPushButton;
class QStackedWidget;
class QVBoxLayout;

class ExtensionCatalogueView final : public QWidget {
    Q_OBJECT
public:
    explicit ExtensionCatalogueView(CoreClient *client, QWidget *parent = nullptr);
    ~ExtensionCatalogueView() override;
    void open(const ExtensionStatus &extension, const ExtensionDestination &destination);
    void leave();

signals:
    void backRequested();
    void accountsRequested(QString extension, QString account);
    void destinationRequested(QString extension, QString destination);

private:
    void reopen();
    void requestPage(ExtensionCatalogue::Query query);
    void requestDetail(const ExtensionCatalogue::Item &item);
    void accept(ExtensionCatalogue::Update update);
    void back();
    void controls();
    void displayPage(ExtensionCatalogue::Page page, const ExtensionCatalogue::Presentation &presentation);
    void displayDetail(const ExtensionCatalogue::Item &item, const ExtensionCatalogue::Presentation &presentation);
    void render(QVBoxLayout *layout, const QVector<ExtensionCatalogue::Component> &components, bool detail);
    void collection(QVBoxLayout *layout, const QVector<int> &rows, bool grid);
    void action(QVBoxLayout *layout, const ExtensionCatalogue::Component &component);
    void clearPage();
    void clearDetail();

    QPointer<CoreClient> m_client;
    QUuid m_route;
    quint64 m_serial = 0;
    QString m_extension, m_destination, m_account;
    QVector<ExtensionDestination> m_destinations;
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
