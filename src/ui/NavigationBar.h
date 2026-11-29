#pragma once

#include "extensions/ExtensionTypes.h"

#include <QVector>
#include <QWidget>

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

    void setActiveSection(Section section);
    void setExtensions(const QVector<ExtensionStatus> &extensions, const QString &activeExtensionId = {});
    void scheduleThemeRefresh();

signals:
    void sectionRequested(Section section);
    void historyRequested();
    void extensionCatalogueRequested(QString extensionId, QString destinationId);
    void manageExtensionsRequested(QString extensionId);

protected:
    void changeEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    void applyTheme();
    void rebuildExtensionControls();

    Section m_active = Section::Library;
    QVector<ExtensionStatus> m_extensions;
    QString m_activeExtensionId;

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
