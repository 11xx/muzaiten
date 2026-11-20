#pragma once

#include "extensions/ExtensionTypes.h"
#include <QDialog>

class CoreClient;
class QLabel;
class QPushButton;
class QTableWidget;

class ExtensionsDialog final : public QDialog {
    Q_OBJECT
public:
    explicit ExtensionsDialog(CoreClient *client, QWidget *parent = nullptr);

private:
    void refresh();
    void updateActions();
    void setSelectedEnabled(bool enabled, const QStringList &grants = {});
    void grantOptional();
    void changeConnection(bool remove);
    void invokeSelectedAction();
    const ExtensionStatus *selected() const;
    CoreClient *m_client = nullptr;
    QTableWidget *m_table = nullptr;
    QLabel *m_message = nullptr;
    QPushButton *m_enable = nullptr;
    QPushButton *m_disable = nullptr;
    QPushButton *m_grant = nullptr;
    QPushButton *m_connect = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_action = nullptr;
    QVector<ExtensionStatus> m_extensions;
    quint64 m_revision = 0;
    bool m_refreshPending = false;
    bool m_mutating = false;
};
