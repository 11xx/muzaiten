#pragma once

#include "extensions/ExtensionTypes.h"
#include <QDialog>
#include <QPointer>
#include <atomic>
#include <memory>

namespace ExtensionSignIn { struct View; struct Prompt; }

class CoreClient;
class QComboBox;
class QLabel;
class QPushButton;
class QTableWidget;

class ExtensionsDialog final : public QDialog {
    Q_OBJECT
public:
    explicit ExtensionsDialog(CoreClient *client, QWidget *parent = nullptr, QString extension = {}, QString account = {});
    ~ExtensionsDialog() override;

private:
    void refresh();
    void updateActions();
    void selectSecretBackend(int index);
    void promptForPassphrase(bool create);
    void copyCredentials();
    void setSelectedEnabled(bool enabled, const QStringList &grants = {});
    void grantOptional();
    void changeConnection(bool remove);
    void invokeSelectedAction();
    void signIn();
    void cancelSignIn();
    void refreshSignIn();
    void showSignIn(const ExtensionSignIn::View &view, const ExtensionSignIn::Prompt &prompt);
    void launchSignInUrl(const QString &ticket);
    const ExtensionStatus *selected() const;
    QPointer<CoreClient> m_client;
    QString m_requestedExtension, m_requestedAccount, m_accountExtension;
    QPointer<QDialog> m_prompt;
    QString m_signInExtension, m_signInOwner, m_promptTicket, m_signInMessage;
    bool m_signInQuery = false, m_signInDirty = false, m_promptWaiting = false;
    QTableWidget *m_table = nullptr;
    QLabel *m_message = nullptr;
    QComboBox *m_secretBackend = nullptr;
    QLabel *m_secretStatus = nullptr;
    QLabel *m_vaultStatus = nullptr;
    QLabel *m_copyStatus = nullptr;
    QPushButton *m_createVault = nullptr;
    QPushButton *m_unlockVault = nullptr;
    QPushButton *m_lockVault = nullptr;
    QPushButton *m_copyCredentials = nullptr;
    std::shared_ptr<std::atomic_bool> m_copyPermit;
    bool m_storageLoaded = false, m_vaultUnlocked = false, m_vaultOpening = false;
    QPushButton *m_enable = nullptr;
    QPushButton *m_disable = nullptr;
    QPushButton *m_grant = nullptr;
    QPushButton *m_connect = nullptr;
    QPushButton *m_signIn = nullptr;
    QPushButton *m_remove = nullptr;
    QPushButton *m_action = nullptr;
    QVector<ExtensionStatus> m_extensions;
    quint64 m_revision = 0;
    bool m_refreshPending = false;
    bool m_mutating = false;
};
