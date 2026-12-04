#pragma once

#include "extensions/ExtensionTypes.h"

#include <QSet>
#include <QStringList>
#include <QVector>
#include <QWidget>

class QHBoxLayout;
class QPushButton;
class QToolButton;
class QFrame;

class NavigationBar final : public QWidget {
    Q_OBJECT
public:
    enum class Section {
        Library,
        Queue,
        Playlists,
        Files,
        Search,
        Extensions
    };

    explicit NavigationBar(QWidget *parent = nullptr);

    void openDefaultExtension();
    void setActiveSection(Section section);
    void setExtensions(const QVector<ExtensionStatus> &extensions, const QString &activeExtensionId = {});
    void scheduleThemeRefresh();

    static QStringList defaultTabOrder();
    static QString tabLabel(const QString &tabId);
    QStringList tabOrder() const;
    QSet<QString> hiddenTabs() const;
    void setTabConfig(const QStringList &order, const QSet<QString> &hidden);
    QString tabConfigJson() const;
    void applyTabConfigJson(const QString &json);

signals:
    void sectionRequested(Section section);
    void historyRequested();
    void extensionCatalogueRequested(QString extensionId, QString destinationId);
    void manageExtensionsRequested(QString extensionId);
    void customizeTabsRequested();
    void hideTabBarRequested();

protected:
    void changeEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    void applyTheme();
    void rebuildTabLayout();
    void rebuildExtensionControls();
    QToolButton *buttonForTabId(const QString &tabId) const;

    Section m_active = Section::Library;
    QVector<ExtensionStatus> m_extensions;
    QString m_activeExtensionId;
    QStringList m_tabOrder;
    QSet<QString> m_hiddenTabs;

    QHBoxLayout *m_tabLayout = nullptr;
    QToolButton *m_libraryBtn = nullptr;
    QToolButton *m_queueBtn = nullptr;
    QToolButton *m_playlistsBtn = nullptr;
    QToolButton *m_filesBtn = nullptr;
    QToolButton *m_searchBtn = nullptr;
    QToolButton *m_historyBtn = nullptr;
    QFrame *m_extDivider = nullptr;
    QToolButton *m_extensionBtn = nullptr;
    QPushButton *m_attentionBtn = nullptr;
    QColor m_separatorColor;
    bool m_themeRefreshScheduled = false;
};
