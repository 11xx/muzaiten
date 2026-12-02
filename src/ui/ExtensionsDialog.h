#pragma once

#include "extensions/ExtensionTypes.h"
#include <QDialog>
#include <QPointer>
#include <atomic>
#include <memory>

namespace ExtensionSignIn { struct View; struct Prompt; }

class CoreClient;
class QAction;
class QCheckBox;
class QComboBox;
class QFrame;
class QLabel;
class QMenu;
class QPushButton;
class QTableWidget;
class QToolButton;
class QWidget;

class ExtensionsDialog final : public QDialog {
    Q_OBJECT
public:
    explicit ExtensionsDialog(CoreClient *client, QWidget *parent = nullptr, QString extension = {}, QString account = {});
    ~ExtensionsDialog() override;

signals:
    void openCatalogueRequested(QString extensionId, QString destinationId);

protected:
    void changeEvent(QEvent *event) override;

private:
    void applyTheme();
    void refresh();
    void updateActions();
    void updateInspector();
    void updateBannerButtonLabel();
    void selectSecretBackend(int index);
    void promptForPassphrase(bool create);
    void copyCredentials();
    void approveSelectedUpdate(bool migrateSession);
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

    QLabel *m_trustNotice = nullptr;
    QTableWidget *m_table = nullptr;

    // Details Inspector
    QFrame *m_inspector = nullptr;
    QLabel *m_detailName = nullptr;
    QLabel *m_detailVersion = nullptr;
    QLabel *m_detailStatusPill = nullptr;
    QFrame *m_updateBanner = nullptr;
    QLabel *m_updateSummary = nullptr;
    QLabel *m_updateCaps = nullptr;
    QCheckBox *m_keepSessionCheck = nullptr;
    QPushButton *m_updateBtn = nullptr;
    QString m_updateBannerExtensionId;
    bool m_updateBannerHadSession = false;
    QLabel *m_detailAccount = nullptr;
    QLabel *m_detailCaps = nullptr;
    QLabel *m_detailActivityLabel = nullptr;
    QLabel *m_detailActivity = nullptr;
    QLabel *m_message = nullptr;

    // Progressive-disclosure Credential Storage footer
    QFrame *m_storageFooter = nullptr;
    QComboBox *m_secretBackend = nullptr;
    QLabel *m_secretStatus = nullptr;
    QPushButton *m_vaultToggle = nullptr;
    QWidget *m_vaultPanel = nullptr;
    QLabel *m_vaultStatus = nullptr;
    QLabel *m_copyStatus = nullptr;
    QPushButton *m_createVault = nullptr;
    QPushButton *m_unlockVault = nullptr;
    QPushButton *m_lockVault = nullptr;
    QPushButton *m_copyCredentials = nullptr;
    std::shared_ptr<std::atomic_bool> m_copyPermit;
    bool m_storageLoaded = false, m_vaultUnlocked = false, m_vaultOpening = false;
    bool m_vaultExpandedManually = false;

    // Streamlined state-driven primary controls + Manage overflow menu
    QPushButton *m_openBtn = nullptr;
    QPushButton *m_enable = nullptr;
    QPushButton *m_signIn = nullptr;
    QToolButton *m_manageBtn = nullptr;
    QMenu *m_manageMenu = nullptr;
    QAction *m_signInMenuAction = nullptr;
    QAction *m_connectAction = nullptr;
    QAction *m_grantAction = nullptr;
    QAction *m_action = nullptr;
    QAction *m_updateFreshAction = nullptr;
    QAction *m_disableAction = nullptr;
    QAction *m_removeAction = nullptr;

    QVector<ExtensionStatus> m_extensions;
    quint64 m_revision = 0;
    bool m_refreshPending = false;
    bool m_mutating = false;
};
