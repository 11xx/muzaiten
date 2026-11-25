#include "ui/ScrobbleCredentialsDialog.h"

#include "extensions/ExtensionHost.h"
#include "runtime/CoreClient.h"
#include "ui/VaultPrompt.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>

namespace {
using Backend = ExtensionSecretBackend;
using Result = ScrobbleSessions::Result;

QString storageLabel(Backend backend)
{
    switch (backend) {
    case Backend::Keyring: return QStringLiteral("System keyring");
    case Backend::Passphrase: return QStringLiteral("Passphrase vault");
    case Backend::SessionMemory: return QStringLiteral("Session only");
    }
    Q_UNREACHABLE();
}

QString disconnectConfirmationText(const ScrobbleSessions::Status &status)
{
    if (status.legacyRetained) {
        if (status.backend) {
            return status.legacy
                ? QStringLiteral("Remove the private credential for this destination? "
                                 "The retained legacy settings copy and pending listens are kept.")
                : QStringLiteral("Remove the active credential for this destination? "
                                 "Pending listens are kept.");
        }
        return QStringLiteral("Disconnect this destination from the retained legacy settings copy? "
                              "The original settings copy and pending listens are kept.");
    }
    if (status.backend && status.legacy) {
        return QStringLiteral("Remove the active credential and the legacy settings copy for this destination? "
                              "Pending listens are kept.");
    }
    if (status.backend) {
        return QStringLiteral("Remove the active credential for this destination? "
                              "Pending listens are kept.");
    }
    if (status.environmentActive) {
        return QStringLiteral("Disconnect this destination and ignore the environment token? "
                              "Pending listens are kept.");
    }
    return QStringLiteral("Remove the legacy settings credential for this destination? "
                          "Pending listens are kept.");
}

class CredentialsDialog final : public QDialog {
public:
    CredentialsDialog(CoreClient &client, QWidget *parent, const ScrobbleDestination &destination)
        : QDialog(parent), m_client(client), m_id(destination.id)
    {
        setObjectName(QStringLiteral("scrobbleCredentialsDialog"));
        setWindowTitle(QStringLiteral("Credentials for %1").arg(destination.name));
        auto *form = new QFormLayout(this);
        m_status = label(form, QStringLiteral("scrobbleCredentialStatus"));
        m_legacy = label(form, QStringLiteral("scrobbleLegacyStatus"));
        m_choice = scrobbleStorageChoices(this);
        form->addRow(QStringLiteral("Storage"), m_choice);
        m_hint = label(form, QStringLiteral("scrobbleStorageHint"));
        m_token = new QLineEdit(this);
        m_token->setObjectName(QStringLiteral("scrobbleNewToken"));
        m_token->setPlaceholderText(QStringLiteral("Enter a new user token"));
        m_token->setEchoMode(QLineEdit::Password);
        m_token->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhSensitiveData | Qt::ImhNoPredictiveText);
        m_token->setVisible(m_id != ScrobbleDestinationConfig::lastFmId());
        form->addRow(m_token);
        auto *actions = new QHBoxLayout;
        m_adopt = button(actions, QStringLiteral("Move to private storage"), QStringLiteral("scrobbleAdopt"));
        m_store = button(actions, QStringLiteral("Save token"), QStringLiteral("scrobbleStore"));
        m_store->setVisible(m_token->isVisibleTo(this));
        m_disconnect = button(actions, QStringLiteral("Disconnect"), QStringLiteral("scrobbleDisconnect"));
        form->addRow(actions);

        auto *vault = new QHBoxLayout;
        m_create = button(vault, QStringLiteral("Create vault…"), QStringLiteral("scrobbleVaultCreate"));
        m_unlock = button(vault, QStringLiteral("Unlock vault…"), QStringLiteral("scrobbleVaultUnlock"));
        m_lock = button(vault, QStringLiteral("Lock vault"), QStringLiteral("scrobbleVaultLock"));
        form->addRow(vault);
        m_vaultStatus = label(form, QStringLiteral("scrobbleVaultStatus"));
        m_result = label(form, QStringLiteral("scrobbleCredentialResult"));

        auto *footer = new QDialogButtonBox(QDialogButtonBox::Close, this);
        auto *refreshStatus = footer->addButton(QStringLiteral("Refresh status"), QDialogButtonBox::ActionRole);
        auto *retry = footer->addButton(QStringLiteral("Resume scrobbling"), QDialogButtonBox::ActionRole);
        retry->setObjectName(QStringLiteral("scrobbleResume"));
        form->addRow(footer);
        connect(footer, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(refreshStatus, &QPushButton::clicked, this, [this] { refresh(); });
        connect(retry, &QPushButton::clicked, this, [this] {
            m_client.post([id = m_id](AppCore &core) { core.retryScrobbleCredential(id); });
        });
        connect(m_choice, &QComboBox::currentIndexChanged, this, [this] { render(); });
        connect(m_token, &QLineEdit::textChanged, this, [this] { render(); });
        connect(m_adopt, &QPushButton::clicked, this, [this] {
            const auto selected = selectedScrobbleStorage(m_choice);
            run([selected](AppCore &core, const QString &id, ScrobbleSessions::Done done) {
                core.adoptScrobbleCredential(id, selected, std::move(done));
            }, QStringLiteral("Private copy verified. The original settings copy is kept."));
        });
        connect(m_store, &QPushButton::clicked, this, [this] {
            auto token = ScrobbleSessions::secret(m_token->text().trimmed());
            m_token->clear();
            if (!token) {
                m_result->setText(QStringLiteral("Enter a valid single-line token of up to 16 KiB."));
                return;
            }
            const auto selected = selectedScrobbleStorage(m_choice);
            run([selected, token = std::move(token)](AppCore &core, const QString &id, ScrobbleSessions::Done done) {
                core.storeScrobbleCredential(id, selected, token, std::move(done));
            }, QStringLiteral("Token saved."));
        });
        connect(m_disconnect, &QPushButton::clicked, this, [this] {
            if (!m_view || (!m_view->backend && !m_view->legacyActive && !m_view->environmentActive)) return;
            if (QMessageBox::question(this, QStringLiteral("Disconnect scrobbler"),
                    disconnectConfirmationText(*m_view),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes) return;
            run([](AppCore &core, const QString &id, ScrobbleSessions::Done done) {
                core.disconnectScrobbleCredential(id, std::move(done));
            }, QStringLiteral("Disconnected."));
        });
        connect(m_create, &QPushButton::clicked, this, [this] {
            openVaultPrompt(m_client, this, true, QStringLiteral("scrobble"));
        });
        connect(m_unlock, &QPushButton::clicked, this, [this] {
            openVaultPrompt(m_client, this, false, QStringLiteral("scrobble"));
        });
        connect(m_lock, &QPushButton::clicked, this, [this] {
            m_client.post([](AppCore &core) { core.scrobbleSecrets().lockVault(); });
        });
        connect(&m_client, &CoreClient::scrobbleCredentialsChanged, this, [this](const QString &id) {
            if (id.isEmpty() || id == m_id) refresh();
        });
        render();
        refresh();
    }

private:
    QLabel *label(QFormLayout *form, const QString &name)
    {
        auto *widget = new QLabel(this);
        widget->setObjectName(name);
        widget->setTextFormat(Qt::PlainText);
        widget->setWordWrap(true);
        form->addRow(widget);
        return widget;
    }

    QPushButton *button(QHBoxLayout *row, const QString &text, const QString &name)
    {
        auto *widget = new QPushButton(text, this);
        widget->setObjectName(name);
        widget->setAutoDefault(false);
        row->addWidget(widget);
        return widget;
    }

    void refresh()
    {
        const auto revision = ++m_revision;
        m_client.post([id = m_id, owner = QPointer<CredentialsDialog>(this), revision](AppCore &core) {
            const auto vault = core.scrobbleSecrets().vaultState();
            core.scrobbleCredentialStatus(id, [owner, vault, revision](ScrobbleSessions::Status status) {
                if (!owner) return;
                QMetaObject::invokeMethod(owner, [owner, vault, status, revision] {
                    if (!owner || revision != owner->m_revision) return;
                    owner->m_view = status;
                    owner->m_vault = vault;
                    if (status.backend) owner->m_choice->setCurrentIndex(
                        owner->m_choice->findData(static_cast<int>(*status.backend)));
                    owner->render();
                }, Qt::QueuedConnection);
            });
        });
    }

    using Action = std::function<void(AppCore &, const QString &, ScrobbleSessions::Done)>;
    void run(Action action, const QString &success)
    {
        m_busy = true;
        m_result->setText(QStringLiteral("Checking credential storage…"));
        render();
        m_client.post([id = m_id, owner = QPointer<CredentialsDialog>(this), action = std::move(action), success](AppCore &core) {
            action(core, id, [owner, success](Result result) {
                if (!owner) return;
                QMetaObject::invokeMethod(owner, [owner, success, result] {
                    if (!owner) return;
                    owner->m_busy = false;
                    owner->m_result->setText(result == Result::Ok ? success : scrobbleStorageOutcome(result));
                    owner->refresh();
                    owner->render();
                }, Qt::QueuedConnection);
            });
        });
    }

    void render()
    {
        const bool ready = m_view.has_value() && !m_busy;
        const auto status = m_view.value_or(ScrobbleSessions::Status{});
        const auto choice = selectedScrobbleStorage(m_choice);
        const bool legacy = status.legacyActive;
        m_status->setText(!m_view
            ? QStringLiteral("Checking credential storage…")
            : status.result == Result::Missing && status.environmentActive
                ? QStringLiteral("Using environment token (LISTENBRAINZ_TOKEN)")
                : scrobbleStorageOutcome(status.result));
        m_legacy->setText(status.legacy
            ? (legacy ? QStringLiteral("A legacy settings copy is present. Moving it keeps that copy.")
                      : QStringLiteral("The legacy settings copy is retained and inactive."))
            : QString());
        m_legacy->setVisible(status.legacy);
        m_choice->setEnabled(ready && !status.backend);
        m_hint->setText(choice == Backend::SessionMemory
            ? QStringLiteral("The token is held until Muzaiten exits. Moving a legacy credential requires persistent storage.")
            : choice == Backend::Passphrase
                ? QStringLiteral("Unlock this profile’s shared vault before storing or using credentials.")
                : QStringLiteral("Use an unlocked persistent collection in the system keyring."));
        m_token->setEnabled(ready && !legacy);
        m_store->setEnabled(ready && !legacy && !m_token->text().trimmed().isEmpty());
        m_adopt->setEnabled(ready && legacy && choice != Backend::SessionMemory);
        m_disconnect->setEnabled(ready && (status.backend.has_value() || status.legacyActive || status.environmentActive));
        m_create->setEnabled(!m_busy && !m_vault.unlocked && !m_vault.opening);
        m_unlock->setEnabled(m_create->isEnabled());
        m_lock->setEnabled(!m_busy && (m_vault.unlocked || m_vault.opening));
        m_vaultStatus->setText(m_vault.opening ? QStringLiteral("Opening vault…")
            : m_vault.unlocked ? QStringLiteral("Vault unlocked")
            : m_vault.result == Result::Locked ? QStringLiteral("Vault locked")
            : scrobbleStorageOutcome(m_vault.result));
    }

    CoreClient &m_client;
    QString m_id;
    quint64 m_revision = 0;
    bool m_busy = false;
    std::optional<ScrobbleSessions::Status> m_view;
    ExtensionSecrets::VaultState m_vault;
    QComboBox *m_choice = nullptr;
    QLineEdit *m_token = nullptr;
    QLabel *m_status = nullptr, *m_legacy = nullptr, *m_hint = nullptr, *m_vaultStatus = nullptr, *m_result = nullptr;
    QPushButton *m_adopt = nullptr, *m_store = nullptr, *m_disconnect = nullptr, *m_create = nullptr,
                *m_unlock = nullptr, *m_lock = nullptr;
};
}

QComboBox *scrobbleStorageChoices(QWidget *parent)
{
    auto *choice = new QComboBox(parent);
    choice->setObjectName(QStringLiteral("scrobbleStorageChoice"));
    for (const auto backend : {Backend::Keyring, Backend::Passphrase, Backend::SessionMemory})
        choice->addItem(storageLabel(backend), static_cast<int>(backend));
    return choice;
}

ExtensionSecretBackend selectedScrobbleStorage(const QComboBox *choice)
{
    return static_cast<Backend>(choice->currentData().toInt());
}

QString scrobbleStorageOutcome(ScrobbleSessions::Result result)
{
    switch (result) {
    case Result::Ok: return QStringLiteral("Credential available");
    case Result::Missing: return QStringLiteral("No credential in this storage");
    case Result::Locked: return QStringLiteral("Storage is locked");
    case Result::Denied: return QStringLiteral("Storage access was denied");
    case Result::Unavailable: return QStringLiteral("Storage is unavailable or the operation could not be verified");
    case Result::Busy: return QStringLiteral("Storage is busy. Try again.");
    case Result::Cancelled: return QStringLiteral("The destination or storage changed. Try again.");
    case Result::ReadOnly: return QStringLiteral("Storage is read-only");
    case Result::Damaged: return QStringLiteral("The vault is damaged");
    case Result::Unsupported: return QStringLiteral("The vault format is unsupported");
    case Result::AuthenticationFailed: return QStringLiteral("The vault passphrase was rejected");
    case Result::InvalidPassphrase: return QStringLiteral("Enter a valid passphrase");
    case Result::WrongProfile: return QStringLiteral("The vault belongs to a different profile");
    case Result::Conflict: return QStringLiteral("The stored values conflict or changed during verification");
    case Result::VolatileDestination: return QStringLiteral("Choose a persistent keyring collection");
    }
    Q_UNREACHABLE();
}

void showScrobbleCredentials(CoreClient &client, QWidget *parent, const ScrobbleDestination &destination)
{
    CredentialsDialog dialog(client, parent, destination);
    dialog.exec();
}
