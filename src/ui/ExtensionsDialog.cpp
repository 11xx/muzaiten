#include "ui/ExtensionsDialog.h"
#include "ui/VaultPrompt.h"

#include "app/AppCore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionAuth.h"
#include "runtime/CoreClient.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>

namespace {
using Backend = ExtensionSecretBackend;
using SecretResult = ExtensionSecrets::Result;
constexpr Backend backends[] = {Backend::Keyring, Backend::SessionMemory, Backend::Passphrase};

QString backendLabel(Backend backend)
{
    switch (backend) {
    case Backend::Keyring: return QStringLiteral("OS keyring");
    case Backend::SessionMemory: return QStringLiteral("Memory for this session");
    case Backend::Passphrase: return QStringLiteral("Passphrase vault");
    }
    Q_UNREACHABLE();
}

QString secretStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == Backend::SessionMemory)
        return QStringLiteral("Credentials stay in memory for this session only (no passphrase vault needed).");
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
        return QStringLiteral("Uses your desktop OS keyring automatically (no passphrase vault needed). Checked when an extension requests a credential.");
    case ExtensionSecretHealth::Ready:
        return QStringLiteral("Using your desktop OS keyring automatically (no passphrase vault needed).");
    case ExtensionSecretHealth::Locked: return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied: return QStringLiteral("The OS keyring denied access.");
    default: return QStringLiteral("The OS keyring is unavailable. Switch storage to Passphrase vault or Memory for this session.");
    }
}

QString vaultDescription(ExtensionSecrets::VaultState vault, Backend backend)
{
    if (vault.opening) return QStringLiteral("Checking passphrase vault…");
    if (backend != Backend::Passphrase) {
        if (vault.unlocked)
            return QStringLiteral("Optional passphrase vault unlocked (not active while %1 is selected).").arg(backendLabel(backend));
        if (vault.result == SecretResult::Ok || vault.result == SecretResult::Missing || vault.result == SecretResult::Locked)
            return QStringLiteral("Passphrase vault is optional — only needed if you switch Credential storage to Passphrase vault on a desktop without an OS keyring.");
    }
    switch (vault.result) {
    case SecretResult::Ok:
    case SecretResult::Missing:
        if (vault.unlocked) return QStringLiteral("Passphrase vault unlocked.");
        return QStringLiteral("Create a passphrase vault for this profile.");
    case SecretResult::Locked: return QStringLiteral("The passphrase vault is locked.");
    case SecretResult::Denied: return QStringLiteral("Check the passphrase vault’s file permissions.");
    case SecretResult::VolatileDestination:
    case SecretResult::Unavailable: return QStringLiteral("The passphrase vault is unavailable.");
    case SecretResult::ReadOnly: return QStringLiteral("The passphrase vault is read-only.");
    case SecretResult::Damaged: return QStringLiteral("The passphrase vault is damaged.");
    case SecretResult::Unsupported: return QStringLiteral("This passphrase vault format or KDF is unsupported.");
    case SecretResult::WrongProfile: return QStringLiteral("The passphrase vault belongs to a different profile.");
    case SecretResult::AuthenticationFailed: return QStringLiteral("The passphrase did not authenticate this vault. Check the passphrase and try again.");
    case SecretResult::InvalidPassphrase: return QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text.");
    case SecretResult::Conflict: return QStringLiteral("A passphrase vault already exists. Use Unlock vault.");
    case SecretResult::Busy: return QStringLiteral("Credential storage is busy. Try again.");
    case SecretResult::Cancelled: return QStringLiteral("The vault operation was cancelled.");
    }
    Q_UNREACHABLE();
}

QString capabilityLabel(const QString &cap)
{
    if (cap == QStringLiteral("secrets"))
        return QStringLiteral("Save sign-in credentials in Credential storage (secrets)");
    if (cap == QStringLiteral("connections"))
        return QStringLiteral("Connect an account session (connections)");
    if (cap == QStringLiteral("auth.interaction"))
        return QStringLiteral("Interactive sign-in prompts (auth.interaction)");
    if (cap == QStringLiteral("catalogue"))
        return QStringLiteral("Browse catalogue and search (catalogue)");
    if (cap == QStringLiteral("resource.fetch"))
        return QStringLiteral("Fetch cover artwork (resource.fetch)");
    if (cap == QStringLiteral("lease"))
        return QStringLiteral("Keep stream playback leases alive (lease)");
    if (cap == QStringLiteral("playlists.write"))
        return QStringLiteral("Edit remote playlists and track likes/dislikes (playlists.write)");
    if (cap == QStringLiteral("radio"))
        return QStringLiteral("Seed and tune extension radio (radio)");
    if (cap == QStringLiteral("work.status"))
        return QStringLiteral("Report background work status (work.status)");
    if (cap == QStringLiteral("library.read"))
        return QStringLiteral("Read owned library records (library.read)");
    if (cap == QStringLiteral("library.command"))
        return QStringLiteral("Enqueue tracks or propose links in library (library.command)");
    if (cap == QStringLiteral("library.files"))
        return QStringLiteral("Access local library file paths (library.files)");
    return cap;
}

bool defaultCheckedOptionalCapability(const QString &cap)
{
    return cap != QStringLiteral("library.files")
        && cap != QStringLiteral("library.read")
        && cap != QStringLiteral("library.command");
}

QString transferOutcome(SecretResult result)
{
    switch (result) {
    case SecretResult::Ok: return QStringLiteral("Destination verified");
    case SecretResult::Missing: return QStringLiteral("No source value");
    case SecretResult::Conflict: return QStringLiteral("Values conflict or changed during verification");
    case SecretResult::Locked: return QStringLiteral("Storage is locked");
    case SecretResult::Denied: return QStringLiteral("Access denied");
    case SecretResult::ReadOnly: return QStringLiteral("Storage is read-only");
    case SecretResult::Unsupported: return QStringLiteral("Unsupported vault");
    case SecretResult::Damaged: return QStringLiteral("Damaged vault");
    case SecretResult::WrongProfile: return QStringLiteral("Vault belongs to a different profile");
    case SecretResult::VolatileDestination: return QStringLiteral("The destination keyring is for this session only");
    case SecretResult::Busy: return QStringLiteral("Storage is busy");
    case SecretResult::Cancelled: return QStringLiteral("Cancelled or connection changed");
    default: return QStringLiteral("Storage unavailable or verification incomplete");
    }
}

struct StorageView {
    QVector<ExtensionStatus> extensions;
    ExtensionSecretStatus storage;
    ExtensionSecrets::VaultState vault;
};
}

ExtensionsDialog::ExtensionsDialog(CoreClient *client, QWidget *parent, QString extension, QString account)
    : QDialog(parent), m_client(client), m_requestedExtension(extension),
      m_requestedAccount(std::move(account)), m_accountExtension(std::move(extension))
{
    setWindowTitle(QStringLiteral("Extensions"));
    resize(900, 420);
    auto *layout = new QVBoxLayout(this);
    auto *trust = new QLabel(QStringLiteral("Extensions are separate local programs. They run with your permissions and are not sandboxed."), this);
    trust->setWordWrap(true);
    layout->addWidget(trust);
    m_table = new QTableWidget(0, 6, this);
    m_table->setAccessibleName(QStringLiteral("Extension account and operation status"));
    m_table->setHorizontalHeaderLabels({QStringLiteral("Extension"), QStringLiteral("Version"),
        QStringLiteral("State"), QStringLiteral("Undelivered reports"), QStringLiteral("Oldest report"), QStringLiteral("Status and error")});
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Stretch);
    layout->addWidget(m_table, 1);
    m_message = new QLabel(QStringLiteral("Loading extensions"), this);
    m_message->setWordWrap(true);
    layout->addWidget(m_message);
    auto *storage = new QFormLayout;
    m_secretBackend = new QComboBox(this);
    m_secretBackend->setObjectName(QStringLiteral("extensionSecretBackend"));
    for (const auto backend : backends) m_secretBackend->addItem(backendLabel(backend));
    m_secretBackend->setEnabled(false);
    storage->addRow(QStringLiteral("Credential storage"), m_secretBackend);
    m_secretStatus = new QLabel(this);
    m_secretStatus->setObjectName(QStringLiteral("extensionSecretStatus"));
    m_secretStatus->setWordWrap(true);
    storage->addRow(m_secretStatus);
    auto *vaultActions = new QHBoxLayout;
    m_createVault = new QPushButton(QStringLiteral("Create vault…"), this);
    m_unlockVault = new QPushButton(QStringLiteral("Unlock vault…"), this);
    m_lockVault = new QPushButton(QStringLiteral("Lock vault"), this);
    m_copyCredentials = new QPushButton(QStringLiteral("Copy credentials…"), this);
    m_createVault->setObjectName(QStringLiteral("extensionVaultCreate"));
    m_unlockVault->setObjectName(QStringLiteral("extensionVaultUnlock"));
    m_lockVault->setObjectName(QStringLiteral("extensionVaultLock"));
    m_copyCredentials->setObjectName(QStringLiteral("extensionCopyCredentials"));
    vaultActions->addWidget(m_createVault);
    vaultActions->addWidget(m_unlockVault);
    vaultActions->addWidget(m_lockVault);
    vaultActions->addWidget(m_copyCredentials);
    vaultActions->addStretch();
    storage->addRow(vaultActions);
    m_vaultStatus = new QLabel(this);
    m_vaultStatus->setObjectName(QStringLiteral("extensionVaultStatus"));
    m_vaultStatus->setWordWrap(true);
    storage->addRow(m_vaultStatus);
    m_copyStatus = new QLabel(this);
    m_copyStatus->setObjectName(QStringLiteral("extensionCopyStatus"));
    m_copyStatus->setTextFormat(Qt::PlainText);
    m_copyStatus->setWordWrap(true);
    m_copyStatus->hide();
    storage->addRow(m_copyStatus);
    connect(m_createVault, &QPushButton::clicked, this, [this] { promptForPassphrase(true); });
    connect(m_unlockVault, &QPushButton::clicked, this, [this] { promptForPassphrase(false); });
    connect(m_lockVault, &QPushButton::clicked, this, [this] {
        if (m_client) m_client->post([](AppCore &core) {
            if (auto *host = core.extensionHost()) host->lockSecretVault();
        });
    });
    connect(m_copyCredentials, &QPushButton::clicked, this, &ExtensionsDialog::copyCredentials);
    connect(this, &QDialog::finished, this, [this] { if (m_copyPermit) *m_copyPermit = false; });
    layout->addLayout(storage);
    connect(m_secretBackend, &QComboBox::activated, this, &ExtensionsDialog::selectSecretBackend);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    m_enable = buttons->addButton(QStringLiteral("Enable"), QDialogButtonBox::ActionRole);
    m_disable = buttons->addButton(QStringLiteral("Disable"), QDialogButtonBox::ActionRole);
    m_grant = buttons->addButton(QStringLiteral("Grant capability…"), QDialogButtonBox::ActionRole);
    m_connect = buttons->addButton(QStringLiteral("Connect"), QDialogButtonBox::ActionRole);
    m_signIn = buttons->addButton(QStringLiteral("Sign in…"), QDialogButtonBox::ActionRole);
    m_signIn->setObjectName(QStringLiteral("extensionSignIn"));
    m_remove = buttons->addButton(QStringLiteral("Remove connection…"), QDialogButtonBox::ActionRole);
    m_action = buttons->addButton(QStringLiteral("Run action…"), QDialogButtonBox::ActionRole);
    auto *reload = buttons->addButton(QStringLiteral("Refresh"), QDialogButtonBox::ActionRole);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(reload, &QPushButton::clicked, this, &ExtensionsDialog::refresh);
    connect(m_enable, &QPushButton::clicked, this, [this] { setSelectedEnabled(true); });
    connect(m_disable, &QPushButton::clicked, this, [this] { setSelectedEnabled(false); });
    connect(m_grant, &QPushButton::clicked, this, &ExtensionsDialog::grantOptional);
    connect(m_connect, &QPushButton::clicked, this, [this] { changeConnection(false); });
    connect(m_signIn, &QPushButton::clicked, this, &ExtensionsDialog::signIn);
    connect(this, &QDialog::finished, this, &ExtensionsDialog::cancelSignIn);
    connect(m_remove, &QPushButton::clicked, this, [this] { changeConnection(true); });
    connect(m_action, &QPushButton::clicked, this, &ExtensionsDialog::invokeSelectedAction);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &ExtensionsDialog::updateActions);
    layout->addWidget(buttons);
    auto *timer = new QTimer(this);
    timer->setInterval(2000);
    connect(timer, &QTimer::timeout, this, &ExtensionsDialog::refresh);
    timer->start();
    if (m_client) {
        connect(m_client, &CoreClient::extensionsChanged, this, &ExtensionsDialog::refresh);
        connect(m_client, &CoreClient::extensionsChanged, this, &ExtensionsDialog::refreshSignIn);
    }
    updateActions();
    refresh();
}

ExtensionsDialog::~ExtensionsDialog()
{
    if (m_copyPermit) *m_copyPermit = false;
    cancelSignIn();
}

const ExtensionStatus *ExtensionsDialog::selected() const
{
    const int row = m_table->currentRow();
    return row >= 0 && row < m_extensions.size() ? &m_extensions.at(row) : nullptr;
}

void ExtensionsDialog::updateActions()
{
    const ExtensionStatus *extension = selected();
    const bool blocked = extension && (extension->state == ExtensionStatus::State::Crashed
        || extension->state == ExtensionStatus::State::Refused);
    const bool enabled = extension && !blocked && extension->state != ExtensionStatus::State::Disabled
        && extension->state != ExtensionStatus::State::NeedsApproval;
    const bool credentialConnection = enabled && extension->granted.contains(QStringLiteral("secrets"))
        && std::ranges::any_of(extension->connections, [](const auto &row) { return row.connected && !row.retired; });
    m_createVault->setEnabled(m_storageLoaded && !m_mutating && !m_vaultUnlocked && !m_vaultOpening);
    m_unlockVault->setEnabled(m_createVault->isEnabled());
    m_lockVault->setEnabled(m_vaultUnlocked || m_vaultOpening);
    m_lockVault->setText(m_vaultOpening ? QStringLiteral("Cancel vault operation") : QStringLiteral("Lock vault"));
    m_copyCredentials->setEnabled(m_copyPermit ? bool(*m_copyPermit)
        : m_storageLoaded && !m_mutating && !m_vaultOpening && credentialConnection);
    m_copyCredentials->setText(m_copyPermit ? QStringLiteral("Cancel copy") : QStringLiteral("Copy credentials…"));
    m_enable->setEnabled(extension && !m_mutating && !enabled);
    m_enable->setText(extension && extension->state == ExtensionStatus::State::NeedsApproval
        ? QStringLiteral("Approve and enable")
        : blocked ? QStringLiteral("Re-enable") : QStringLiteral("Enable"));
    m_disable->setEnabled(extension && !m_mutating && extension->state != ExtensionStatus::State::Disabled);
    m_grant->setEnabled(extension && !m_mutating && !blocked
        && std::any_of(extension->availableOptional.cbegin(), extension->availableOptional.cend(),
            [extension](const auto &cap) { return !extension->granted.contains(cap); }));
    m_connect->setEnabled(enabled && !m_mutating && extension->granted.contains(QStringLiteral("connections")));
    m_connect->setToolTip(!extension ? QString()
        : !enabled ? QStringLiteral("Enable the extension first.")
        : !extension->granted.contains(QStringLiteral("connections"))
            ? QStringLiteral("Grant the 'connections' capability first.")
            : QStringLiteral("Start the extension and open its account connection."));
    m_signIn->setText(m_signInOwner.isEmpty() ? QStringLiteral("Sign in…") : QStringLiteral("Cancel sign-in"));
    m_signIn->setEnabled(!m_signInOwner.isEmpty() || (enabled && !m_mutating && extension->signInAvailable));
    m_signIn->setToolTip(!extension ? QString()
        : !m_signInOwner.isEmpty() ? QStringLiteral("Cancel the active sign-in flow.")
        : !enabled ? QStringLiteral("Enable the extension first.")
        : !extension->granted.contains(QStringLiteral("connections")) || !extension->granted.contains(QStringLiteral("auth.interaction"))
            ? QStringLiteral("Grant 'connections' and 'auth.interaction' capabilities, then connect to enable sign-in.")
            : !extension->signInAvailable
                ? QStringLiteral("Click Connect first to start the extension before signing in.")
                : QStringLiteral("Sign in to your account for this extension."));
    m_remove->setEnabled(extension && !m_mutating
        && std::any_of(extension->connections.cbegin(), extension->connections.cend(), [](const auto &row) { return !row.retired; }));
    m_action->setEnabled(extension && !m_mutating && extensionCanInvokeActions(extension->state)
        && !extension->actions.isEmpty());
}

void ExtensionsDialog::refresh()
{
    if (!m_client || m_refreshPending || m_mutating) return;
    m_refreshPending = true;
    const quint64 revision = ++m_revision;
    m_client->queryValue(this, [](AppCore &core) {
        const auto *host = core.extensionHost();
        return host ? std::optional(StorageView{host->extensions(), host->secretStatus(), host->secretVaultState()})
                    : std::nullopt;
    }, [this, revision](Async::Result<std::optional<StorageView>> result) {
        m_refreshPending = false;
        if (revision != m_revision) { refresh(); return; }
        if (!result.ok()) { m_message->setText(result.error.message); return; }
        if (!*result.value) return;
        QString keep = std::exchange(m_requestedExtension, {});
        if (keep.isEmpty() && selected()) keep = selected()->id;
        auto &[extensions, storage, vault] = **result.value;
        m_extensions = std::move(extensions);
        m_storageLoaded = true;
        m_vaultUnlocked = vault.unlocked;
        m_vaultOpening = vault.opening;
        m_secretBackend->setCurrentIndex(static_cast<int>(std::ranges::find(backends, storage.backend) - backends));
        m_secretBackend->setEnabled(true);
        m_secretStatus->setText(storage.backend == Backend::Passphrase ? QString() : secretStorageDescription(storage));
        m_secretStatus->setVisible(storage.backend != Backend::Passphrase);
        m_vaultStatus->setText(vaultDescription(vault, storage.backend));
        m_table->setRowCount(static_cast<int>(m_extensions.size()));
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        int selectedRow = -1;
        for (int row = 0; row < m_extensions.size(); ++row) {
            const auto &extension = m_extensions.at(row);
            const QString age = extension.oldestUnackedMs > 0
                ? QStringLiteral("%1 s ago").arg(qMax<qint64>(0, (now - extension.oldestUnackedMs) / 1000)) : QString();
            QString message = extension.lastError.isEmpty() ? extension.message
                : extension.message + QStringLiteral("\n") + extension.lastError;
            QStringList details;
            details.append(extension.granted.isEmpty() ? QStringLiteral("Granted: none")
                : QStringLiteral("Granted: %1").arg(extension.granted.join(QStringLiteral(", "))));
            for (const auto &status : extension.readiness) {
                auto line = QStringLiteral("%1: %2").arg(status.capability, extensionReadinessName(status.state));
                if (status.connection) line += QStringLiteral(" (%1)").arg(status.connection->id);
                if (!status.reason.isEmpty()) line += QStringLiteral(" (%1)").arg(status.reason);
                details.append(line);
            }
            for (const auto &connection : extension.connections) {
                const auto state = connection.retired ? QStringLiteral("retired")
                    : connection.connected ? QStringLiteral("connected") : QStringLiteral("disconnected");
                auto line = QStringLiteral("%1 (%2): %3 active, %4 pending, %5 with unknown outcome")
                    .arg(connection.ref.id, state).arg(connection.work.active)
                    .arg(connection.work.pending ? QString::number(*connection.work.pending) : QStringLiteral("unknown"))
                    .arg(connection.work.unknown ? QString::number(*connection.work.unknown) : QStringLiteral("unknown"));
                if (extension.id == m_accountExtension && connection.ref.id == m_requestedAccount)
                    line.prepend(QStringLiteral("Viewed account: "));
                if (connection.work.nextWakeMs > 0)
                    line += QStringLiteral(", wake %1").arg(QDateTime::fromMSecsSinceEpoch(connection.work.nextWakeMs).toString(Qt::ISODate));
                details.append(line);
            }
            if (!message.isEmpty()) details.prepend(message);
            message = details.join(QLatin1Char('\n'));
            const QStringList values{extension.name, extension.version, extensionStateName(extension.state),
                QString::number(extension.outboxBacklog), age, message};
            for (int column = 0; column < values.size(); ++column) {
                auto *item = new QTableWidgetItem(values.at(column));
                const auto tooltip = column == 0 ? extension.id : values.at(column);
                item->setToolTip(QStringLiteral("<qt>%1</qt>").arg(
                    tooltip.toHtmlEscaped().replace(QLatin1Char('\n'), QStringLiteral("<br>"))));
                m_table->setItem(row, column, item);
            }
            m_table->resizeRowToContents(row);
            if (extension.id == keep) selectedRow = row;
        }
        if (selectedRow >= 0) m_table->selectRow(selectedRow);
        else if (!m_extensions.isEmpty()) m_table->selectRow(0);
        m_message->setText(!m_signInMessage.isEmpty() ? m_signInMessage
            : m_extensions.isEmpty() ? QStringLiteral("No extensions are installed.")
            : QStringLiteral("Disabling keeps every undelivered report. Changed programs require approval again."));
        updateActions();
    });
}

void ExtensionsDialog::selectSecretBackend(int index)
{
    if (!m_client || m_mutating || index < 0 || index >= std::ssize(backends)) return;
    const auto backend = backends[index];
    ++m_revision;
    m_mutating = true;
    m_secretBackend->setEnabled(false);
    updateActions();
    m_client->queryValue(this, [backend](AppCore &core) {
        auto *host = core.extensionHost();
        return host && host->selectSecretBackend(backend);
    }, [this](Async::Result<bool> result) {
        m_mutating = false;
        if (!result.ok() || !*result.value)
            QMessageBox::warning(this, QStringLiteral("Credential storage"),
                                 QStringLiteral("Could not save the credential storage choice."));
        refresh();
    });
}

void ExtensionsDialog::promptForPassphrase(bool create)
{
    if (!m_client || m_mutating || m_vaultUnlocked || m_vaultOpening) return;
    openVaultPrompt(*m_client, this, create, QStringLiteral("extension"));
}

void ExtensionsDialog::copyCredentials()
{
    if (m_copyPermit) {
        *m_copyPermit = false;
        updateActions();
        return;
    }
    const auto *entry = selected();
    if (!entry || !m_client || m_mutating) return;
    const auto connection = std::ranges::find_if(entry->connections, [](const auto &row) {
        return row.connected && !row.retired;
    });
    if (connection == entry->connections.end()) return;
    const auto ref = connection->ref;
    const auto id = entry->id;
    const auto source = backends[m_secretBackend->currentIndex()];
    QList<Backend> destinations;
    QStringList labels;
    for (const auto backend : {Backend::Keyring, Backend::Passphrase}) {
        if (backend == source) continue;
        destinations.append(backend);
        labels.append(backendLabel(backend));
    }
    if (source == Backend::Passphrase) {
        destinations.append(Backend::Keyring);
        labels.append(QStringLiteral("OS keyring, then remove verified vault copies"));
    }
    QInputDialog prompt(this);
    prompt.setWindowTitle(QStringLiteral("Copy credentials"));
    prompt.setLabelText(QStringLiteral("Copy registered credentials for %1 (%2) from %3. Unlock the vault first if it is involved. "
                                       "Source copies are kept unless you ask to remove verified vault copies.")
        .arg(entry->name, ref.id, backendLabel(source)));
    if (auto *label = prompt.findChild<QLabel *>()) label->setTextFormat(Qt::PlainText);
    prompt.setComboBoxItems(labels);
    prompt.setComboBoxEditable(false);
    if (prompt.exec() != QDialog::Accepted || !m_client) return;
    const auto option = labels.indexOf(prompt.textValue());
    if (option < 0) return;
    const auto destination = destinations.at(option);
    const bool removeVaultSource = source == Backend::Passphrase && option == 1;
    m_copyPermit = std::make_shared<std::atomic_bool>(true);
    m_mutating = true;
    ++m_revision;
    m_secretBackend->setEnabled(false);
    m_copyStatus->setText(QStringLiteral("Copying credentials…"));
    m_copyStatus->show();
    updateActions();
    const auto heading = QStringLiteral("Copy results for %1 (%2)\nFrom %3 to %4")
        .arg(id, ref.id, backendLabel(source), backendLabel(destination));
    const auto complete = [dialog = QPointer<ExtensionsDialog>(this), heading](ExtensionSecrets::TransferReport report) {
        QMetaObject::invokeMethod(QCoreApplication::instance(), [dialog, report = std::move(report), heading] {
            if (!dialog) return;
            dialog->m_copyPermit.reset();
            dialog->m_mutating = false;
            QStringList lines{heading};
            if (report.result != SecretResult::Ok) lines << transferOutcome(report.result);
            for (const auto &row : report.entries) {
                auto line = QStringLiteral("%1 (%2)").arg(row.slot, transferOutcome(row.result));
                if (row.sourceRemoval)
                    line += *row.sourceRemoval == SecretResult::Ok ? QStringLiteral(". Vault copy removed")
                        : QStringLiteral(". Vault removal unconfirmed (%1)").arg(transferOutcome(*row.sourceRemoval));
                lines << line;
            }
            dialog->m_copyStatus->setText(lines.join(u'\n'));
            dialog->updateActions();
            dialog->refresh();
        }, Qt::QueuedConnection);
    };
    m_client->post([id, ref, source, destination, removeVaultSource, complete, permit = m_copyPermit](AppCore &core) {
        if (auto *host = core.extensionHost())
            host->transferSecrets(id, ref, source, destination, removeVaultSource, permit, complete);
        else complete({SecretResult::Unavailable, {}});
    });
}

void ExtensionsDialog::setSelectedEnabled(bool enabled, const QStringList &grants)
{
    const auto *entry = selected();
    if (!entry || !m_client || m_mutating) return;
    const ExtensionStatus extension = *entry;
    bool acknowledgeBacklog = false;
    QStringList effectiveGrants = grants;
    if (enabled) {
        QStringList ungrantedOptional;
        if (effectiveGrants.isEmpty()) {
            for (const auto &cap : extension.availableOptional) {
                if (!extension.granted.contains(cap)) ungrantedOptional.append(cap);
            }
        }
        QDialog confirm(this);
        confirm.setWindowTitle(QStringLiteral("Enable extension"));
        confirm.setMinimumWidth(460);
        auto *layout = new QVBoxLayout(&confirm);
        const QString changed = extension.state == ExtensionStatus::State::NeedsApproval
            ? QStringLiteral("The manifest or executable changed. Approve the current program again?\n\n") : QString();
        const QString requested = effectiveGrants.isEmpty() ? QString()
            : QStringLiteral("Grant protocol capabilities: %1?\n\n").arg(effectiveGrants.join(QStringLiteral(", ")));
        auto *summary = new QLabel(changed + requested
            + QStringLiteral("Enable \"%1\"?\n\nProgram: %2\n\nThis runs unsandboxed code with your user permissions, including access to files and the network. Only enable programs you trust.")
                .arg(extension.name, extension.executable), &confirm);
        summary->setTextFormat(Qt::PlainText);
        summary->setWordWrap(true);
        layout->addWidget(summary);

        QVector<QPair<QString, QCheckBox *>> optionalChecks;
        if (!ungrantedOptional.isEmpty()) {
            auto *optHeading = new QLabel(QStringLiteral("Optional capabilities to grant now:"), &confirm);
            optHeading->setTextFormat(Qt::PlainText);
            layout->addWidget(optHeading);
            for (const auto &cap : ungrantedOptional) {
                auto *box = new QCheckBox(capabilityLabel(cap), &confirm);
                box->setChecked(defaultCheckedOptionalCapability(cap));
                layout->addWidget(box);
                optionalChecks.append({cap, box});
            }
        }

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &confirm);
        auto *approve = buttons->addButton(effectiveGrants.isEmpty() ? QStringLiteral("Enable") : QStringLiteral("Grant"),
            QDialogButtonBox::AcceptRole);
        approve->setDefault(false);
        connect(buttons, &QDialogButtonBox::accepted, &confirm, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &confirm, &QDialog::reject);
        layout->addWidget(buttons);
        if (confirm.exec() != QDialog::Accepted) return;
        for (const auto &[cap, box] : optionalChecks) {
            if (box->isChecked() && !effectiveGrants.contains(cap)) effectiveGrants.append(cap);
        }
    } else if (extension.outboxBacklog > 0) {
        if (QMessageBox::question(this, QStringLiteral("Disable extension"),
            QStringLiteral("\"%1\" has %2 undelivered reports. Disable it and keep these reports until it is enabled again?")
                .arg(extension.name).arg(extension.outboxBacklog), QMessageBox::Yes | QMessageBox::Cancel,
            QMessageBox::Cancel) != QMessageBox::Yes) return;
        acknowledgeBacklog = true;
    }
    m_mutating = true;
    ++m_revision;
    updateActions();
    m_client->query(this, [id = extension.id, enabled, acknowledgeBacklog, effectiveGrants](AppCore &core) {
        auto *host = core.extensionHost();
        if (!host) return QJsonObject{{QStringLiteral("error"), QStringLiteral("Extensions are unavailable.")}};
        const bool ok = host->setEnabled(id, enabled, acknowledgeBacklog, effectiveGrants);
        if (ok && enabled) {
            const auto all = host->extensions();
            const auto it = std::ranges::find_if(all, [&](const auto &item) { return item.id == id; });
            if (it != all.end() && it->granted.contains(QStringLiteral("connections"))) {
                host->handleIpc(QStringLiteral("extensions-connect"), {{QStringLiteral("id"), id}});
            }
        }
        return QJsonObject{{QStringLiteral("ok"), ok}, {QStringLiteral("error"), host->lastError()}};
    }, [this](Async::Result<QJsonObject> result) {
        m_mutating = false;
        if (!result.ok() || !result.value->value(QStringLiteral("ok")).toBool()) {
            const QString error = result.ok() ? result.value->value(QStringLiteral("error")).toString() : result.error.message;
            QMessageBox::warning(this, QStringLiteral("Extensions"), error);
        }
        updateActions();
        refresh();
    });
}

void ExtensionsDialog::grantOptional()
{
    const auto *entry = selected();
    if (!entry || m_mutating) return;
    QStringList options;
    for (const auto &cap : entry->availableOptional) if (!entry->granted.contains(cap)) options.append(cap);
    if (options.isEmpty()) return;

    QDialog picker(this);
    picker.setWindowTitle(QStringLiteral("Grant capabilities"));
    picker.setMinimumWidth(440);
    auto *layout = new QVBoxLayout(&picker);
    auto *prompt = new QLabel(QStringLiteral("Select optional capabilities to grant to \"%1\":").arg(entry->name), &picker);
    prompt->setTextFormat(Qt::PlainText);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);
    QVector<QPair<QString, QCheckBox *>> checks;
    for (const auto &cap : options) {
        auto *box = new QCheckBox(capabilityLabel(cap), &picker);
        box->setChecked(defaultCheckedOptionalCapability(cap));
        layout->addWidget(box);
        checks.append({cap, box});
    }
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &picker);
    connect(buttons, &QDialogButtonBox::accepted, &picker, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &picker, &QDialog::reject);
    layout->addWidget(buttons);
    if (picker.exec() != QDialog::Accepted) return;

    QStringList chosen;
    for (const auto &[cap, box] : checks) {
        if (box->isChecked()) chosen.append(cap);
    }
    if (!chosen.isEmpty()) setSelectedEnabled(true, chosen);
}
void ExtensionsDialog::changeConnection(bool remove)
{
    const auto *entry = selected();
    if (!entry || !m_client || m_mutating) return;
    QJsonObject args{{QStringLiteral("id"), entry->id}};
    if (remove) {
        const auto current = std::find_if(entry->connections.cbegin(), entry->connections.cend(),
            [](const auto &row) { return !row.retired; });
        if (current == entry->connections.cend()) return;
        const auto ref = current->ref;
        if (QMessageBox::question(this, QStringLiteral("Remove connection"),
            QStringLiteral("Remove this connection? Unresolved work stays associated with it."),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes) return;
        args.insert(QStringLiteral("connection"), ref.id);
        args.insert(QStringLiteral("generation"), ref.generation);
    }
    m_mutating = true;
    ++m_revision;
    updateActions();
    m_client->query(this, [args, remove](AppCore &core) {
        return core.extensionHost() ? core.extensionHost()->handleIpc(
            remove ? QStringLiteral("extensions-remove-connection") : QStringLiteral("extensions-connect"), args)
            : QJsonObject{{QStringLiteral("error"), QStringLiteral("Extensions are unavailable.")}};
    }, [this](Async::Result<QJsonObject> result) {
        m_mutating = false;
        if (!result.ok() || !result.value->value(QStringLiteral("ok")).toBool()) {
            const auto error = result.ok() ? result.value->value(QStringLiteral("error")).toString() : result.error.message;
            QMessageBox::warning(this, QStringLiteral("Extensions"), error);
        }
        updateActions();
        refresh();
    });
}

namespace {
bool openSignInUrl(const QUrl &url)
{
    if (url.isEmpty()) return false;
    const auto program = QStandardPaths::findExecutable(QStringLiteral("xdg-open"));
    if (program.isEmpty()) return false;
    // Qt platform launch diagnostics can include the full URL.
    QProcess launcher;
    launcher.setProgram(program);
    launcher.setArguments({url.toString(QUrl::FullyEncoded)});
    launcher.setStandardInputFile(QProcess::nullDevice());
    launcher.setStandardOutputFile(QProcess::nullDevice());
    launcher.setStandardErrorFile(QProcess::nullDevice());
    return launcher.startDetached();
}

QString signInMessage(ExtensionSignIn::State state)
{
    using enum ExtensionSignIn::State;
    switch (state) {
    case Pending: return QStringLiteral("Waiting for the extension’s sign-in request.");
    case Finished: return QStringLiteral("Sign-in interaction finished. See the extension’s status for account readiness.");
    case Cancelled: return QStringLiteral("Sign-in cancelled.");
    case TimedOut: return QStringLiteral("Sign-in timed out.");
    case Unavailable: return QStringLiteral("Native sign-in is unavailable for this connection.");
    case Failed: return QStringLiteral("The extension could not complete sign-in.");
    case Invalidated: return QStringLiteral("Sign-in ended because the extension or connection changed.");
    }
    return {};
}
}

void ExtensionsDialog::signIn()
{
    using ExtensionSignIn::State;
    if (!m_signInOwner.isEmpty()) {
        cancelSignIn();
        return;
    }
    const auto *entry = selected();
    if (!entry || !m_client || !entry->signInAvailable) return;
    const auto connection = std::ranges::find_if(entry->connections, [](const auto &row) { return row.connected; });
    if (connection == entry->connections.end()) return;
    m_signInExtension = entry->id;
    m_signInOwner = QUuid::createUuid().toString(QUuid::Id128);
    m_message->setText(m_signInMessage = signInMessage(State::Pending));
    updateActions();
    m_client->queryValue(this, [id = entry->id, ref = connection->ref, owner = m_signInOwner](AppCore &core) {
        return core.extensionHost() && core.extensionHost()->beginSignIn(id, ref, owner);
    }, [this, owner = m_signInOwner](Async::Result<bool> result) {
        if (owner != m_signInOwner) return;
        if (!result.ok() || !*result.value) {
            m_signInOwner.clear();
            m_message->setText(m_signInMessage = signInMessage(State::Unavailable));
            updateActions();
            return;
        }
        refreshSignIn();
    });
}

void ExtensionsDialog::cancelSignIn()
{
    if (m_signInOwner.isEmpty()) return;
    if (m_client) m_client->post([id = m_signInExtension, owner = m_signInOwner](AppCore &core) {
        if (auto *host = core.extensionHost()) host->cancelSignIn(id, owner);
    });
    m_signInOwner.clear();
    if (m_prompt) { m_prompt->hide(); m_prompt->deleteLater(); m_prompt.clear(); }
    m_message->setText(m_signInMessage = signInMessage(ExtensionSignIn::State::Cancelled));
    updateActions();
}

void ExtensionsDialog::refreshSignIn()
{
    if (m_signInOwner.isEmpty() || !m_client) return;
    if (m_signInQuery) { m_signInDirty = true; return; }
    m_signInQuery = true;
    m_client->queryValue(this, [id = m_signInExtension, owner = m_signInOwner](AppCore &core) {
        return core.extensionHost() ? core.extensionHost()->signInView(id, owner) : ExtensionSignIn::View{};
    }, [this, owner = m_signInOwner](Async::Result<ExtensionSignIn::View> result) {
        m_signInQuery = false;
        const bool dirty = std::exchange(m_signInDirty, false);
        if (owner == m_signInOwner) {
            using ExtensionSignIn::State;
            const auto view = result.ok() ? *result.value : ExtensionSignIn::View{};
            if (view.prompt) {
                showSignIn(view, *view.prompt);
            } else if (m_prompt) {
                m_prompt->hide();
                m_prompt->deleteLater();
                m_prompt.clear();
            }
            if (view.state != State::Pending) {
                m_signInOwner.clear();
                m_message->setText(m_signInMessage = signInMessage(view.state));
                updateActions();
            }
        }
        if (dirty) refreshSignIn();
    });
}

void ExtensionsDialog::showSignIn(const ExtensionSignIn::View &view, const ExtensionSignIn::Prompt &prompt)
{
    using namespace ExtensionSignIn;
    if (m_prompt && m_promptTicket == prompt.ticket && m_promptWaiting == prompt.waiting) return;
    if (m_prompt) { m_prompt->hide(); m_prompt->deleteLater(); }
    m_promptTicket = prompt.ticket;
    m_promptWaiting = prompt.waiting;
    auto *dialog = new QDialog(this);
    m_prompt = dialog;
    dialog->setObjectName(QStringLiteral("extensionSignInPrompt"));
    dialog->setWindowTitle(QStringLiteral("Extension sign-in"));
    dialog->setMinimumWidth(420);
    auto *layout = new QVBoxLayout(dialog);
    const auto label = [dialog, layout](const QString &text) {
        auto *widget = new QLabel(text, dialog);
        widget->setTextFormat(Qt::PlainText);
        widget->setWordWrap(true);
        layout->addWidget(widget);
        return widget;
    };
    label(view.extensionName);
    label(QStringLiteral("Connection %1").arg(view.connectionId));
    label(prompt.purpose);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, dialog);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    connect(dialog, &QDialog::rejected, this, [this, dialog] {
        if (m_prompt == dialog) cancelSignIn();
    });

    QComboBox *choices = nullptr;
    QLineEdit *secret = nullptr;
    bool opensUrl = false;
    QString action = QStringLiteral("Confirm");
    if (const auto *choose = std::get_if<Choose>(&prompt.form)) {
        choices = new QComboBox(dialog);
        for (const auto &choice : choose->options) choices->addItem(choice.label, choice.id);
        layout->addWidget(choices);
        action = QStringLiteral("Choose");
    } else if (const auto *credential = std::get_if<MaskedInput>(&prompt.form)) {
        label(credential->credential == QStringLiteral("password") ? QStringLiteral("Password")
            : credential->credential == QStringLiteral("token") ? QStringLiteral("Access token") : QStringLiteral("One-time code"));
        secret = new QLineEdit(dialog);
        secret->setEchoMode(QLineEdit::Password);
        secret->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText | Qt::ImhSensitiveData);
        layout->addWidget(secret);
        action = QStringLiteral("Submit");
    } else if (std::holds_alternative<Loopback>(prompt.form)) {
        if (prompt.waiting) label(QStringLiteral("Waiting for the browser callback."));
        action = QStringLiteral("Wait for callback");
    } else {
        const auto *device = std::get_if<DeviceCode>(&prompt.form);
        const auto *url = std::get_if<OpenUrl>(&prompt.form);
        if (device) {
            label(QStringLiteral("Copy or note this code before opening the browser."));
            label(device->code)->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        }
        if (device || url) {
            label(QStringLiteral("Open %1 in the browser?").arg(device ? device->url.authority() : url->url.authority()));
            action = QStringLiteral("Open browser");
            opensUrl = true;
        }
    }

    auto *accept = buttons->addButton(action, QDialogButtonBox::ActionRole);
    accept->setObjectName(QStringLiteral("extensionSignInAccept"));
    accept->setAutoDefault(false);
    accept->setEnabled(!secret && !prompt.waiting);
    if (secret) {
        auto *limit = label(QStringLiteral("Enter valid text of at most 1,024 UTF-8 bytes."));
        limit->hide();
        connect(secret, &QLineEdit::textChanged, accept, [accept, limit](const QString &text) {
            const bool valid = validMaskedValue(text);
            accept->setEnabled(valid);
            limit->setVisible(!text.isEmpty() && !valid);
        });
    }
    connect(accept, &QPushButton::clicked, dialog, [this, dialog, choices, secret, accept, opensUrl, ticket = prompt.ticket] {
        if (!m_client || m_prompt != dialog) return;
        if (opensUrl) {
            accept->setEnabled(false);
            launchSignInUrl(ticket);
            return;
        }
        const auto value = choices ? choices->currentData().toString() : secret ? secret->text() : QString();
        if (secret) { secret->clear(); secret->setEnabled(false); }
        accept->setEnabled(false);
        m_client->post([id = m_signInExtension, owner = m_signInOwner, ticket, value](AppCore &core) {
            if (auto *host = core.extensionHost()) host->answerSignIn(id, owner, ticket, value);
        });
    });
    layout->addWidget(buttons);
    dialog->show();
}

void ExtensionsDialog::launchSignInUrl(const QString &ticket)
{
    m_client->queryValue(this, [id = m_signInExtension, owner = m_signInOwner, ticket](AppCore &core) {
        auto *host = core.extensionHost();
        return host ? host->prepareSignInLaunch(id, owner, ticket) : std::shared_ptr<ExtensionSignIn::Launch>{};
    }, [this, id = m_signInExtension, owner = m_signInOwner, ticket](Async::Result<std::shared_ptr<ExtensionSignIn::Launch>> result) {
        if (owner != m_signInOwner || !m_client) return;
        const auto permit = result.ok() ? *result.value : nullptr;
        if (!permit) { refreshSignIn(); return; }
        const auto url = permit->claim();
        const bool opened = openSignInUrl(url);
        m_client->post([id, owner, ticket, opened](AppCore &core) {
            if (auto *host = core.extensionHost()) host->signInLaunched(id, owner, ticket, opened);
        });
    });
}

void ExtensionsDialog::invokeSelectedAction()
{
    const auto *entry = selected();
    if (!entry || !m_client || entry->actions.isEmpty()) return;
    const ExtensionStatus extension = *entry;
    QStringList labels;
    for (const auto &action : extension.actions) labels.push_back(action.label);
    bool accepted = false;
    const QString chosen = QInputDialog::getItem(this, QStringLiteral("Extension action"),
        QStringLiteral("Action:"), labels, 0, false, &accepted);
    if (!accepted) return;
    const qsizetype index = labels.indexOf(chosen);
    if (index < 0) return;
    const auto action = extension.actions.at(index);
    const QString actionId = action.id;
    QJsonObject input;
    if (action.input == QStringLiteral("text")) {
        const QString text = QInputDialog::getText(this, action.label, QStringLiteral("Text:"), QLineEdit::Normal, {}, &accepted);
        if (!accepted) return;
        input.insert(QStringLiteral("text"), text);
    }
    m_client->query(this, [id = extension.id, actionId, input](AppCore &core) {
        return core.extensionHost() ? core.extensionHost()->handleIpc(QStringLiteral("extensions-invoke"),
            {{QStringLiteral("id"), id}, {QStringLiteral("action"), actionId}, {QStringLiteral("input"), input}})
            : QJsonObject{{QStringLiteral("error"), QStringLiteral("Extensions are unavailable.")}};
    }, [this](Async::Result<QJsonObject> result) {
        m_message->setText(!result.ok() ? result.error.message : !result.value->value(QStringLiteral("ok")).toBool()
            ? result.value->value(QStringLiteral("error")).toString() : QStringLiteral("Action requested"));
    });
}
