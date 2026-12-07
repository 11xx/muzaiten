#include "ui/ExtensionsDialog.h"
#include "ui/OverlayScrollBar.h"
#include "ui/PanelBorderStyle.h"
#include "ui/SmoothScroller.h"
#include "ui/VaultPrompt.h"

#include "app/AppCore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionAuth.h"
#include "runtime/CoreClient.h"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTimer>
#include <QToolButton>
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
        return QStringLiteral("Stored in memory for this session only.");
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked:
    case ExtensionSecretHealth::Ready:
        return QStringLiteral("Managed automatically by your desktop OS keyring.");
    case ExtensionSecretHealth::Locked: return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied: return QStringLiteral("The OS keyring denied access.");
    default: return QStringLiteral("OS keyring unavailable. Switch to Passphrase vault or Memory for this session.");
    }
}

QString vaultDescription(ExtensionSecrets::VaultState vault, Backend backend)
{
    if (vault.opening) return QStringLiteral("Checking passphrase vault…");
    if (backend != Backend::Passphrase) {
        if (vault.unlocked)
            return QStringLiteral("Passphrase vault unlocked (not active while %1 is selected).").arg(backendLabel(backend));
        if (vault.result == SecretResult::Ok || vault.result == SecretResult::Missing || vault.result == SecretResult::Locked)
            return QStringLiteral("Passphrase vault is optional. Use it only if your desktop has no OS keyring or you want to copy credentials.");
    }
    switch (vault.result) {
    case SecretResult::Ok:
    case SecretResult::Missing:
        if (vault.unlocked) return QStringLiteral("Passphrase vault unlocked.");
        return QStringLiteral("Create a passphrase vault for this profile.");
    case SecretResult::Locked: return QStringLiteral("The passphrase vault is locked.");
    case SecretResult::Denied: return QStringLiteral("Check the passphrase vault's file permissions.");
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

QString shortCapabilityName(const QString &cap)
{
    if (cap == QStringLiteral("catalogue")) return QStringLiteral("Catalogue");
    if (cap == QStringLiteral("resource.fetch")) return QStringLiteral("Artwork");
    if (cap == QStringLiteral("media.resolve")) return QStringLiteral("Playback");
    if (cap == QStringLiteral("playback.report")) return QStringLiteral("History reporting");
    if (cap == QStringLiteral("actions")) return QStringLiteral("Actions");
    if (cap == QStringLiteral("connections")) return QStringLiteral("Account session");
    if (cap == QStringLiteral("auth.interaction")) return QStringLiteral("Sign-in");
    if (cap == QStringLiteral("secrets")) return QStringLiteral("Credentials");
    if (cap == QStringLiteral("playlists.write")) return QStringLiteral("Playlist edits");
    if (cap == QStringLiteral("radio")) return QStringLiteral("Radio");
    if (cap == QStringLiteral("lease")) return QStringLiteral("Stream leases");
    if (cap == QStringLiteral("work.status")) return QStringLiteral("Work status");
    return cap;
}

bool defaultCheckedOptionalCapability(const QString &cap)
{
    return cap != QStringLiteral("library.files")
        && cap != QStringLiteral("library.read")
        && cap != QStringLiteral("library.command");
}

bool extensionNeedsSignIn(const ExtensionStatus &ext)
{
    return ext.state == ExtensionStatus::State::NeedsSignIn || std::ranges::any_of(ext.readiness, [](const ExtensionReadiness &r) {
        return r.state == ExtensionReadiness::State::NeedsSignIn;
    });
}

bool extensionCatalogueReady(const ExtensionStatus &ext)
{
    return ext.granted.contains(QStringLiteral("catalogue"))
        && std::ranges::any_of(ext.readiness, [](const ExtensionReadiness &r) {
            return r.capability == QStringLiteral("catalogue")
                && r.state == ExtensionReadiness::State::Ready;
        });
}

QString friendlyStatusLabel(const ExtensionStatus &ext)
{
    if (ext.updateAvailable) return QStringLiteral("Update ready");
    switch (ext.state) {
    case ExtensionStatus::State::Disabled: return QStringLiteral("Disabled");
    case ExtensionStatus::State::NeedsUpdate: return QStringLiteral("Needs an update");
    case ExtensionStatus::State::NeedsApproval: return QStringLiteral("Needs approval");
    case ExtensionStatus::State::Stopped: return QStringLiteral("Ready (idle)");
    case ExtensionStatus::State::Starting: return QStringLiteral("Starting…");
    case ExtensionStatus::State::Crashed: return QStringLiteral("Crashed");
    case ExtensionStatus::State::Refused: return QStringLiteral("Unavailable");
    case ExtensionStatus::State::NeedsSignIn: return QStringLiteral("Needs sign-in");
    case ExtensionStatus::State::NeedsAttention:
        return extensionNeedsSignIn(ext) ? QStringLiteral("Needs sign-in") : QStringLiteral("Needs attention");
    case ExtensionStatus::State::Ready:
        return extensionNeedsSignIn(ext) ? QStringLiteral("Needs sign-in") : QStringLiteral("Ready");
    }
    return QStringLiteral("Unavailable");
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
    bool onlineChecks;
};
} // namespace

ExtensionsDialog::ExtensionsDialog(CoreClient *client, QWidget *parent, QString extension, QString account)
    : QDialog(parent), m_client(client), m_requestedExtension(extension),
      m_requestedAccount(std::move(account)), m_accountExtension(std::move(extension))
{
    setWindowTitle(QStringLiteral("Extensions"));
    resize(860, 560);
    setMinimumSize(700, 440);

    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(16, 14, 16, 14);
    outer->setSpacing(12);

    m_trustNotice = new QLabel(
        QStringLiteral("Extensions run locally with your user permissions and are not sandboxed."), this);
    m_trustNotice->setWordWrap(true);
    outer->addWidget(m_trustNotice);

    auto *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setChildrenCollapsible(false);

    // Master list: clean 3-column summary (Extension | Version | Status)
    m_table = new QTableWidget(0, 3, splitter);
    m_table->setObjectName(QStringLiteral("extensionsTable"));
    m_table->setAccessibleName(QStringLiteral("Installed extensions"));
    m_table->setHorizontalHeaderLabels({QStringLiteral("Extension"), QStringLiteral("Version"), QStringLiteral("Status")});
    m_table->verticalHeader()->setVisible(false);
    m_table->verticalHeader()->setDefaultSectionSize(34);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    OverlayScrollBar::install(m_table, Qt::Vertical);
    SmoothScroller::install(m_table, Qt::Vertical);
    m_table->setShowGrid(false);
    m_table->setAlternatingRowColors(true);
    m_table->horizontalHeader()->setHighlightSections(false);
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_table->setMinimumWidth(280);
    splitter->addWidget(m_table);

    // Details Inspector Panel
    m_inspector = new QFrame(splitter);
    m_inspector->setObjectName(QStringLiteral("extensionInspector"));
    auto *inspLayout = new QVBoxLayout(m_inspector);
    inspLayout->setContentsMargins(16, 14, 16, 14);
    inspLayout->setSpacing(10);

    auto *titleRow = new QHBoxLayout;
    titleRow->setSpacing(8);
    m_detailName = new QLabel(QStringLiteral("No extension selected"), m_inspector);
    {
        QFont f = m_detailName->font();
        f.setWeight(QFont::DemiBold);
        f.setPointSizeF(f.pointSizeF() * 1.25);
        m_detailName->setFont(f);
    }
    m_detailVersion = new QLabel(m_inspector);
    m_detailStatusPill = new QLabel(m_inspector);
    m_detailStatusPill->setObjectName(QStringLiteral("extensionStatusPill"));
    titleRow->addWidget(m_detailName);
    m_detailVersion->setTextFormat(Qt::PlainText);
    titleRow->addWidget(m_detailVersion);
    titleRow->addStretch(1);
    titleRow->addWidget(m_detailStatusPill);
    inspLayout->addLayout(titleRow);
    m_autoUpdate = new QCheckBox(QStringLiteral("Automatically install signed updates when idle"), m_inspector);
    m_autoUpdate->setObjectName(QStringLiteral("extensionAutoUpdate"));
    inspLayout->addWidget(m_autoUpdate);
    connect(m_autoUpdate, &QCheckBox::clicked, this, [this](bool enabled) {
        if (!selected() || !m_client) return;
        m_autoUpdate->setEnabled(false);
        m_client->queryValue(this, [id = selected()->id, enabled](AppCore &core) {
            auto *host = core.extensionHost();
            return host ? host->setAutoUpdate(id, enabled) : QJsonObject{{"error", QStringLiteral("Extensions are unavailable.")}};
        }, [this](Async::Result<QJsonObject> result) {
            if (result.ok() && !result.value->value("ok").toBool())
                m_message->setText(result.value->value("error").toString());
            refresh();
        });
    });

    // Update Banner (visible only when extension.updateAvailable == true)
    m_updateBanner = new QFrame(m_inspector);
    m_updateBanner->setObjectName(QStringLiteral("extensionUpdateBanner"));
    auto *updLayout = new QVBoxLayout(m_updateBanner);
    updLayout->setContentsMargins(12, 10, 12, 10);
    updLayout->setSpacing(6);
    m_updateSummary = new QLabel(m_updateBanner);
    {
        QFont f = m_updateSummary->font();
        f.setWeight(QFont::DemiBold);
        m_updateSummary->setFont(f);
    }
    m_updateSummary->setWordWrap(true);
    m_updateCaps = new QLabel(m_updateBanner);
    m_updateCaps->setWordWrap(true);
    m_updateBtn = new QPushButton(QStringLiteral("&Update and keep session"), m_updateBanner);
    m_updateBtn->setObjectName(QStringLiteral("extensionUpdateApply"));
    m_updateBtn->setCursor(Qt::PointingHandCursor);
    updLayout->addWidget(m_updateSummary);
    updLayout->addWidget(m_updateCaps);
    auto *updBtnRow = new QHBoxLayout;
    updBtnRow->addWidget(m_updateBtn);
    updBtnRow->addStretch(1);
    updLayout->addLayout(updBtnRow);
    m_updateBanner->hide();
    inspLayout->addWidget(m_updateBanner);

    auto *detailsScroll = new QScrollArea(m_inspector);
    detailsScroll->setFrameShape(QFrame::NoFrame);
    detailsScroll->setWidgetResizable(true);
    detailsScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    OverlayScrollBar::install(detailsScroll, Qt::Vertical);
    SmoothScroller::install(detailsScroll, Qt::Vertical);
    detailsScroll->viewport()->setAutoFillBackground(false);
    detailsScroll->setStyleSheet(QStringLiteral("QScrollArea { background: transparent; border: none; }"));
    auto *detailsHost = new QWidget(detailsScroll);
    detailsHost->setAutoFillBackground(false);
    auto *detailsForm = new QFormLayout(detailsHost);
    detailsForm->setContentsMargins(0, 2, 4, 2);
    detailsForm->setHorizontalSpacing(14);
    detailsForm->setVerticalSpacing(8);
    detailsForm->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    detailsForm->setRowWrapPolicy(QFormLayout::DontWrapRows);
    detailsForm->setLabelAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_detailAccount = new QLabel(detailsHost);
    m_detailAccount->setWordWrap(true);
    m_detailAccount->setTextFormat(Qt::PlainText);
    m_detailAccount->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_detailAccount->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    m_detailCaps = new QLabel(detailsHost);
    m_detailCaps->setWordWrap(true);
    m_detailCaps->setTextFormat(Qt::PlainText);
    m_detailCaps->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_detailCaps->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    m_detailActivityLabel = new QLabel(QStringLiteral("Diagnostics"), detailsHost);
    m_detailActivity = new QLabel(detailsHost);
    m_detailActivity->setObjectName(QStringLiteral("extensionInspectorDetails"));
    m_detailActivity->setWordWrap(true);
    m_detailActivity->setTextFormat(Qt::PlainText);
    m_detailActivity->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_detailActivity->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    detailsForm->addRow(QStringLiteral("Account"), m_detailAccount);
    detailsForm->addRow(QStringLiteral("Capabilities"), m_detailCaps);
    detailsForm->addRow(m_detailActivityLabel, m_detailActivity);
    detailsScroll->setWidget(detailsHost);
    inspLayout->addWidget(detailsScroll, 1);

    m_message = new QLabel(QStringLiteral("Loading extensions…"), m_inspector);
    m_message->setWordWrap(true);
    m_message->setTextFormat(Qt::PlainText);
    inspLayout->addWidget(m_message);

    // State-driven Primary Action Row inside Inspector (max 2 contextual buttons + Manage menu)
    auto *actionRow = new QHBoxLayout;
    actionRow->setSpacing(8);
    m_openBtn = new QPushButton(QStringLiteral("Open"), m_inspector);
    m_openBtn->setObjectName(QStringLiteral("extensionOpenCatalogue"));
    m_openBtn->setCursor(Qt::PointingHandCursor);
    m_enable = new QPushButton(QStringLiteral("Enable"), m_inspector);
    m_enable->setCursor(Qt::PointingHandCursor);
    m_signIn = new QPushButton(QStringLiteral("Sign in…"), m_inspector);
    m_signIn->setObjectName(QStringLiteral("extensionSignIn"));
    m_signIn->setCursor(Qt::PointingHandCursor);

    m_manageBtn = new QToolButton(m_inspector);
    m_manageBtn->setObjectName(QStringLiteral("extensionManageMenu"));
    m_manageBtn->setText(QStringLiteral("Manage"));
    m_manageBtn->setToolButtonStyle(Qt::ToolButtonTextOnly);
    m_manageBtn->setPopupMode(QToolButton::InstantPopup);
    m_manageBtn->setCursor(Qt::PointingHandCursor);
    m_manageMenu = new QMenu(m_manageBtn);
    m_signInMenuAction = m_manageMenu->addAction(QStringLiteral("Sign in / Switch account…"), this, &ExtensionsDialog::signIn);
    m_connectAction = m_manageMenu->addAction(QStringLiteral("Connect session"), this, [this] { changeConnection(false); });
    m_grantAction = m_manageMenu->addAction(QStringLiteral("Grant capabilities…"), this, &ExtensionsDialog::grantOptional);
    m_action = m_manageMenu->addAction(QStringLiteral("Run action…"), this, &ExtensionsDialog::invokeSelectedAction);
    m_manageMenu->addSeparator();
    m_disableAction = m_manageMenu->addAction(QStringLiteral("Disable extension"), this, [this] { setSelectedEnabled(false); });
    m_removeAction = m_manageMenu->addAction(QStringLiteral("Remove connection…"), this, [this] { changeConnection(true); });
    m_manageMenu->addSeparator();
    m_manageMenu->addAction(QStringLiteral("Refresh"), this, &ExtensionsDialog::refresh);
    m_manageBtn->setMenu(m_manageMenu);

    actionRow->addWidget(m_openBtn);
    actionRow->addWidget(m_enable);
    actionRow->addWidget(m_signIn);
    actionRow->addWidget(m_manageBtn);
    actionRow->addStretch(1);
    inspLayout->addLayout(actionRow);

    splitter->addWidget(m_inspector);
    splitter->setStretchFactor(0, 2);
    splitter->setStretchFactor(1, 3);
    splitter->setSizes({320, 460});
    outer->addWidget(splitter, 1);

    // Progressive Disclosure Credential Storage Footer
    m_storageFooter = new QFrame(this);
    m_storageFooter->setObjectName(QStringLiteral("extensionStorageFooter"));
    auto *storageOuter = new QVBoxLayout(m_storageFooter);
    storageOuter->setContentsMargins(0, 10, 0, 0);
    storageOuter->setSpacing(6);

    m_onlineChecks = new QCheckBox(QStringLiteral("Check GitHub Releases for extension updates"), m_storageFooter);
    storageOuter->addWidget(m_onlineChecks);
    connect(m_onlineChecks, &QCheckBox::clicked, this, [this](bool enabled) {
        m_onlineChecks->setEnabled(false);
        m_client->queryValue(this, [enabled](AppCore &core) {
            return core.extensionHost() && core.extensionHost()->setOnlineReleaseChecks(enabled);
        }, [this](Async::Result<bool> result) {
            if (!result.ok() || !*result.value) m_message->setText(QStringLiteral("Could not save online update checks"));
            refresh();
        });
    });
    m_onlineChecks->setEnabled(false);
    auto *storageRow = new QHBoxLayout;
    storageRow->setSpacing(8);
    storageRow->addWidget(new QLabel(QStringLiteral("Credential storage"), m_storageFooter));
    m_secretBackend = new QComboBox(m_storageFooter);
    m_secretBackend->setObjectName(QStringLiteral("extensionSecretBackend"));
    for (const auto backend : backends) m_secretBackend->addItem(backendLabel(backend));
    m_secretBackend->setEnabled(false);
    storageRow->addWidget(m_secretBackend);

    m_secretStatus = new QLabel(m_storageFooter);
    m_secretStatus->setObjectName(QStringLiteral("extensionSecretStatus"));
    m_secretStatus->setWordWrap(true);
    storageRow->addWidget(m_secretStatus, 1);

    m_vaultToggle = new QPushButton(QStringLiteral("Vault options ▾"), m_storageFooter);
    m_vaultToggle->setObjectName(QStringLiteral("extensionVaultToggle"));
    m_vaultToggle->setCheckable(true);
    m_vaultToggle->setFlat(true);
    m_vaultToggle->setCursor(Qt::PointingHandCursor);
    storageRow->addWidget(m_vaultToggle);
    storageOuter->addLayout(storageRow);

    m_vaultPanel = new QWidget(m_storageFooter);
    auto *vaultPanelLayout = new QVBoxLayout(m_vaultPanel);
    vaultPanelLayout->setContentsMargins(0, 4, 0, 0);
    vaultPanelLayout->setSpacing(6);
    auto *vaultActions = new QHBoxLayout;
    vaultActions->setSpacing(6);
    m_createVault = new QPushButton(QStringLiteral("Create vault…"), m_vaultPanel);
    m_unlockVault = new QPushButton(QStringLiteral("Unlock vault…"), m_vaultPanel);
    m_lockVault = new QPushButton(QStringLiteral("Lock vault"), m_vaultPanel);
    m_copyCredentials = new QPushButton(QStringLiteral("Copy credentials…"), m_vaultPanel);
    m_createVault->setObjectName(QStringLiteral("extensionVaultCreate"));
    m_unlockVault->setObjectName(QStringLiteral("extensionVaultUnlock"));
    m_lockVault->setObjectName(QStringLiteral("extensionVaultLock"));
    m_copyCredentials->setObjectName(QStringLiteral("extensionCopyCredentials"));
    vaultActions->addWidget(m_createVault);
    vaultActions->addWidget(m_unlockVault);
    vaultActions->addWidget(m_lockVault);
    vaultActions->addWidget(m_copyCredentials);
    vaultActions->addStretch(1);
    vaultPanelLayout->addLayout(vaultActions);

    m_vaultStatus = new QLabel(m_vaultPanel);
    m_vaultStatus->setObjectName(QStringLiteral("extensionVaultStatus"));
    m_vaultStatus->setWordWrap(true);
    vaultPanelLayout->addWidget(m_vaultStatus);

    m_copyStatus = new QLabel(m_vaultPanel);
    m_copyStatus->setObjectName(QStringLiteral("extensionCopyStatus"));
    m_copyStatus->setTextFormat(Qt::PlainText);
    m_copyStatus->setWordWrap(true);
    m_copyStatus->hide();
    vaultPanelLayout->addWidget(m_copyStatus);
    m_vaultPanel->hide();
    storageOuter->addWidget(m_vaultPanel);

    outer->addWidget(m_storageFooter);

    auto *closeRow = new QDialogButtonBox(QDialogButtonBox::Close, this);
    if (auto *closeBtn = closeRow->button(QDialogButtonBox::Close)) {
        closeBtn->setAutoDefault(false);
        closeBtn->setDefault(false);
    }
    connect(closeRow, &QDialogButtonBox::rejected, this, &QDialog::reject);
    outer->addWidget(closeRow);

    connect(m_vaultToggle, &QPushButton::toggled, this, [this](bool checked) {
        m_vaultExpandedManually = checked;
        m_vaultPanel->setVisible(checked || m_secretBackend->currentIndex() == 2 || m_vaultUnlocked || !m_copyStatus->text().isEmpty());
        m_vaultToggle->setText(m_vaultPanel->isVisible() ? QStringLiteral("Vault options ▴") : QStringLiteral("Vault options ▾"));
    });
    connect(m_createVault, &QPushButton::clicked, this, [this] { promptForPassphrase(true); });
    connect(m_unlockVault, &QPushButton::clicked, this, [this] { promptForPassphrase(false); });
    connect(m_lockVault, &QPushButton::clicked, this, [this] {
        if (m_client) m_client->post([](AppCore &core) {
            if (auto *host = core.extensionHost()) host->lockSecretVault();
        });
    });
    connect(m_copyCredentials, &QPushButton::clicked, this, &ExtensionsDialog::copyCredentials);
    connect(this, &QDialog::finished, this, [this] { if (m_copyPermit) *m_copyPermit = false; });
    connect(m_secretBackend, &QComboBox::activated, this, &ExtensionsDialog::selectSecretBackend);

    connect(m_openBtn, &QPushButton::clicked, this, [this] {
        const auto *ext = selected();
        if (!ext || ext->destinations.isEmpty()) return;
        emit openCatalogueRequested(ext->id, ext->destinations.first().id);
        accept();
    });
    connect(m_updateBtn, &QPushButton::clicked, this, &ExtensionsDialog::approveSelectedUpdate);
    connect(m_enable, &QPushButton::clicked, this, [this] { setSelectedEnabled(true); });
    connect(m_signIn, &QPushButton::clicked, this, &ExtensionsDialog::signIn);
    connect(this, &QDialog::finished, this, &ExtensionsDialog::cancelSignIn);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, [this] {
        updateInspector();
        updateActions();
    });

    auto *timer = new QTimer(this);
    timer->setInterval(2000);
    connect(timer, &QTimer::timeout, this, &ExtensionsDialog::refresh);
    timer->start();
    if (m_client) {
        connect(m_client, &CoreClient::extensionsChanged, this, &ExtensionsDialog::refresh);
        connect(m_client, &CoreClient::extensionsChanged, this, &ExtensionsDialog::refreshSignIn);
    }

    applyTheme();
    updateInspector();
    updateActions();
    refresh();
}

ExtensionsDialog::~ExtensionsDialog()
{
    if (m_copyPermit) *m_copyPermit = false;
    cancelSignIn();
}

void ExtensionsDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange
        || event->type() == QEvent::ApplicationPaletteChange
        || event->type() == QEvent::ThemeChange) {
        applyTheme();
        QTimer::singleShot(0, this, [this]() {
            applyTheme();
        });
    }
}

void ExtensionsDialog::applyTheme()
{
    const QPalette pal = QApplication::palette(this);
    const QColor sep = panelSeparatorColor(this);
    const QColor text = pal.color(QPalette::WindowText);
    QColor muted = text;
    muted.setAlphaF(0.68f);
    const QColor accent = pal.color(QPalette::Highlight);
    QColor accentSoft = accent;
    accentSoft.setAlphaF(0.14f);
    QColor subtleBg = text;
    subtleBg.setAlphaF(0.03f);

    m_trustNotice->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    m_detailVersion->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    m_secretStatus->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    m_vaultStatus->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));
    m_message->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(muted.name(QColor::HexArgb)));

    m_inspector->setStyleSheet(QStringLiteral(
        "QFrame#extensionInspector { border: 1px solid %1; border-radius: 7px; background: %2; }")
        .arg(sep.name(QColor::HexRgb), subtleBg.name(QColor::HexArgb)));

    m_updateBanner->setStyleSheet(QStringLiteral(
        "QFrame#extensionUpdateBanner { border: 1px solid %1; border-radius: 6px; background: %2; }")
        .arg(accent.name(QColor::HexRgb), accentSoft.name(QColor::HexArgb)));

    m_storageFooter->setStyleSheet(QStringLiteral(
        "QFrame#extensionStorageFooter { border-top: 1px solid %1; }")
        .arg(sep.name(QColor::HexRgb)));

    const QString primaryCss = QStringLiteral(
        "QPushButton { background: %1; color: %2; border: 1px solid transparent; border-radius: 5px; padding: 5px 14px; font-weight: 600; }"
        "QPushButton:focus { border: 1px solid %3; }"
        "QPushButton:disabled { opacity: 0.45; }")
        .arg(accent.name(QColor::HexRgb),
             pal.color(QPalette::HighlightedText).name(QColor::HexRgb),
             text.name(QColor::HexRgb));
    m_updateBtn->setStyleSheet(primaryCss);
    m_openBtn->setStyleSheet(primaryCss);

    m_detailStatusPill->setStyleSheet(QStringLiteral(
        "QLabel#extensionStatusPill { background: %1; color: %2; border-radius: 9px; padding: 2px 9px; font-weight: 600; }")
        .arg(accentSoft.name(QColor::HexArgb), text.name(QColor::HexRgb)));
}

const ExtensionStatus *ExtensionsDialog::selected() const
{
    const int row = m_table->currentRow();
    return row >= 0 && row < m_extensions.size() ? &m_extensions.at(row) : nullptr;
}

void ExtensionsDialog::updateInspector()
{
    const ExtensionStatus *ext = selected();
    m_autoUpdate->setVisible(ext);
    m_autoUpdate->setEnabled(ext && ext->autoUpdateEligible);
    m_autoUpdate->setChecked(ext && ext->autoUpdate);
    m_autoUpdate->setToolTip(ext && ext->autoUpdateEligible
        ? QStringLiteral("Takes effect while online extension checks are on")
        : QStringLiteral("Requires a signed managed release with an update channel"));
    if (!ext) {
        m_detailName->setText(m_extensions.isEmpty() ? QStringLiteral("No extensions installed") : QStringLiteral("Select an extension"));
        m_detailVersion->clear();
        m_detailStatusPill->hide();
        m_updateBanner->hide();
        m_detailAccount->setText(QStringLiteral("None"));
        m_detailCaps->setText(QStringLiteral("None"));
        m_detailActivityLabel->hide();
        m_detailActivity->hide();
        return;
    }

    m_detailName->setText(ext->name);
    QString releaseLabel = QStringLiteral("v%1 · %2 · %3").arg(ext->version, ext->releaseTrust,
        ext->releaseSource == QStringLiteral("local") ? QStringLiteral("Locally managed") : QStringLiteral("Managed"));
    if (!ext->remoteVersion.isEmpty()) releaseLabel += QStringLiteral(" · Update available: %1").arg(ext->remoteVersion);
    if (!ext->autoUpdateReason.isEmpty()) releaseLabel += QStringLiteral(" · ") + ext->autoUpdateReason;
    if (!ext->failedVersion.isEmpty())
        releaseLabel += QStringLiteral(" · Rolled back %1 (%2)").arg(ext->failedVersion, ext->rollbackReason);
    if (!ext->releaseHold.isEmpty()) releaseLabel += QStringLiteral(" · ") + ext->releaseHold;
    m_detailVersion->setText(releaseLabel);
    if (!ext->failedVersion.isEmpty() && ext->rollbackReason.startsWith(QStringLiteral("self_check_"))) {
        m_detailVersion->setToolTip(
            QStringLiteral("Release %1 failed its pre-activation self-check (%2). The previous release remains active.")
                .arg(ext->failedVersion, ext->rollbackReason));
    } else if (!ext->autoUpdateReason.isEmpty() && ext->autoUpdateReason.startsWith(QStringLiteral("Deferred:"))) {
        m_detailVersion->setToolTip(
            QStringLiteral("Activation check deferred while offline or upstream was unavailable; it retries on the next check."));
    } else {
        m_detailVersion->setToolTip(QString());
    }
    m_detailStatusPill->setText(friendlyStatusLabel(*ext));
    m_detailStatusPill->show();

    // Update Banner
    if (ext->updateAvailable) {
        const QString verDiff = (!ext->approvedVersion.isEmpty() && ext->approvedVersion != ext->version)
            ? QStringLiteral("Update ready: v%1 to v%2").arg(ext->approvedVersion, ext->version)
            : QStringLiteral("Updated program detected on disk (v%1)").arg(ext->version);
        m_updateSummary->setText(verDiff);
        if (ext->addedCapabilities.isEmpty()) {
            m_updateCaps->setText(QStringLiteral("No new capabilities requested."));
        } else {
            QStringList names;
            for (const auto &c : ext->addedCapabilities) names.append(shortCapabilityName(c));
            m_updateCaps->setText(QStringLiteral("New capabilities available: %1").arg(names.join(QStringLiteral(", "))));
        }
        m_updateBtn->setText(ext->hasMigratableSession ? QStringLiteral("&Update and keep session") : QStringLiteral("&Approve update"));
        m_updateBanner->show();
    } else if (!ext->reviewDigest.isEmpty()) {
        m_updateSummary->setText(QStringLiteral("Review signed release %1").arg(ext->remoteVersion));
        m_updateCaps->setText(ext->autoUpdateReason);
        m_updateBtn->setText(QStringLiteral("&Install reviewed release"));
        m_updateBanner->show();
    } else {
        m_updateBanner->hide();
    }

    // Account line
    QString accountText;
    if (!ext->accountLabel.isEmpty()) {
        accountText = ext->accountHandle.isEmpty()
            ? ext->accountLabel
            : QStringLiteral("%1 (%2)").arg(ext->accountLabel, ext->accountHandle);
    } else if (extensionNeedsSignIn(*ext)) {
        accountText = QStringLiteral("Sign-in required");
    } else {
        const auto activeConn = std::ranges::find_if(ext->connections, [](const auto &c) { return !c.retired; });
        if (activeConn != ext->connections.end()) {
            accountText = activeConn->connected ? QStringLiteral("Connected") : QStringLiteral("Saved session (idle)");
            if (ext->id == m_accountExtension && activeConn->ref.id == m_requestedAccount)
                accountText += QStringLiteral(" (active view)");
        } else if (ext->granted.contains(QStringLiteral("connections"))) {
            accountText = QStringLiteral("Not connected yet");
        } else {
            accountText = QStringLiteral("Not used");
        }
    }
    m_detailAccount->setText(accountText);

    // Capabilities summary
    if (ext->granted.isEmpty()) {
        m_detailCaps->setText(QStringLiteral("None granted yet"));
    } else {
        QStringList readable;
        for (const auto &cap : ext->granted) {
            const QString s = shortCapabilityName(cap);
            if (!readable.contains(s)) readable.append(s);
        }
        m_detailCaps->setText(readable.join(QStringLiteral(", ")));
    }

    const auto &capacity = ext->streamingCapacity;
    m_detailCaps->setText(m_detailCaps->text()
        + QStringLiteral("\nStreaming: %1 live lease(s), %2 concurrent read(s), %3 ms speculative interval, depth %4")
              .arg(capacity.peakLiveLeases).arg(capacity.concurrentReads)
              .arg(capacity.minSpeculativeResolveIntervalMs).arg(capacity.maxPrefetchDepth));

    // Diagnostics / Activity (shown only when actionable or non-zero)
    QStringList diag;
    if (!ext->message.isEmpty()) diag.append(ext->message);
    if (ext->state == ExtensionStatus::State::NeedsUpdate) diag.append(ext->compatibilityMessage());
    else if (!ext->lastError.isEmpty()) diag.append(ext->lastError);
    if (ext->outboxBacklog > 0) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        const QString age = ext->oldestUnackedMs > 0
            ? QStringLiteral(" (oldest %1 s ago)").arg(qMax<qint64>(0, (nowMs - ext->oldestUnackedMs) / 1000))
            : QString();
        diag.append(QStringLiteral("%1 undelivered playback report(s)%2").arg(ext->outboxBacklog).arg(age));
    }
    for (const auto &r : ext->readiness) {
        if (r.state != ExtensionReadiness::State::Ready) {
            QString line = QStringLiteral("%1: %2").arg(shortCapabilityName(r.capability), extensionReadinessName(r.state));
            if (!r.reason.isEmpty()) line += QStringLiteral(" (%1)").arg(r.reason);
            diag.append(line);
        }
    }
    for (const auto &connection : ext->connections) {
        const bool hasWork = connection.work.active > 0
            || (connection.work.pending && *connection.work.pending > 0)
            || (connection.work.unknown && *connection.work.unknown > 0);
        const bool isViewed = ext->id == m_accountExtension && !m_requestedAccount.isEmpty()
            && connection.ref.id == m_requestedAccount;
        if (hasWork || isViewed || (connection.retired && hasWork)) {
            const auto state = connection.retired ? QStringLiteral("retired")
                : connection.connected ? QStringLiteral("connected") : QStringLiteral("disconnected");
            auto line = QStringLiteral("%1 (%2): %3 active, %4 pending, %5 with unknown outcome")
                .arg(connection.ref.id, state).arg(connection.work.active)
                .arg(connection.work.pending ? QString::number(*connection.work.pending) : QStringLiteral("unknown"))
                .arg(connection.work.unknown ? QString::number(*connection.work.unknown) : QStringLiteral("unknown"));
            if (isViewed) line.prepend(QStringLiteral("Viewed account: "));
            if (connection.work.nextWakeMs > 0)
                line += QStringLiteral(", wake %1").arg(QDateTime::fromMSecsSinceEpoch(connection.work.nextWakeMs).toString(Qt::ISODate));
            diag.append(line);
        }
    }
    const bool showDiag = !diag.isEmpty();
    m_detailActivityLabel->setVisible(showDiag);
    m_detailActivity->setVisible(showDiag);
    if (showDiag) m_detailActivity->setText(diag.join(QLatin1Char('\n')));
}

void ExtensionsDialog::updateActions()
{
    const ExtensionStatus *extension = selected();
    const bool incompatible = extension && extension->state == ExtensionStatus::State::NeedsUpdate;
    const bool blocked = extension && (incompatible || extension->state == ExtensionStatus::State::Crashed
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

    const bool showVault = m_vaultExpandedManually || m_secretBackend->currentIndex() == 2
        || m_vaultUnlocked || m_vaultOpening || !m_copyStatus->text().isEmpty();
    m_vaultPanel->setVisible(showVault);
    m_vaultToggle->setChecked(m_vaultExpandedManually);
    m_vaultToggle->setText(showVault ? QStringLiteral("Vault options ▴") : QStringLiteral("Vault options ▾"));

    m_updateBtn->setEnabled(extension && (extension->updateAvailable || (!extension->reviewDigest.isEmpty() && m_onlineChecks->isChecked())) && !m_mutating);

    const bool canOpen = extension && enabled && !m_mutating && !extension->updateAvailable
        && extension->granted.contains(QStringLiteral("catalogue"))
        && !extension->destinations.isEmpty() && !extensionNeedsSignIn(*extension);
    m_openBtn->setVisible(canOpen);
    m_openBtn->setEnabled(canOpen);

    m_enable->setEnabled(extension && !m_mutating && !incompatible && !enabled);
    m_enable->setText(extension && extension->state == ExtensionStatus::State::NeedsApproval
        ? QStringLiteral("Approve and enable")
        : blocked ? QStringLiteral("Re-enable") : QStringLiteral("Enable"));
    m_enable->setVisible(extension != nullptr && !incompatible && !enabled && !extension->updateAvailable);

    const bool signInActive = !m_signInOwner.isEmpty();
    const bool canSignIn = signInActive || (enabled && !m_mutating && extension->signInAvailable);
    m_signIn->setText(signInActive ? QStringLiteral("Cancel sign-in") : QStringLiteral("Sign in…"));
    m_signIn->setEnabled(canSignIn);
    // Show Sign in as a primary button whenever sign-in is active or the extension is not yet catalogue-ready.
    const bool showSignInPrimary = signInActive || (enabled && !extensionCatalogueReady(*extension));
    m_signIn->setVisible(showSignInPrimary);

    m_manageBtn->setEnabled(extension != nullptr && !m_mutating);
    m_signInMenuAction->setText(signInActive ? QStringLiteral("Cancel sign-in") : QStringLiteral("Sign in / Switch account…"));
    m_signInMenuAction->setEnabled(canSignIn);
    m_connectAction->setEnabled(enabled && !m_mutating && extension->granted.contains(QStringLiteral("connections")));
    m_grantAction->setEnabled(extension && !m_mutating && !blocked
        && std::any_of(extension->availableOptional.cbegin(), extension->availableOptional.cend(),
            [extension](const auto &cap) { return !extension->granted.contains(cap); }));
    m_action->setEnabled(extension && !m_mutating && extensionCanInvokeActions(extension->state)
        && !extension->actions.isEmpty());
    m_disableAction->setEnabled(extension && !m_mutating && extension->state != ExtensionStatus::State::Disabled);
    m_removeAction->setEnabled(extension && !m_mutating
        && std::any_of(extension->connections.cbegin(), extension->connections.cend(), [](const auto &row) { return !row.retired; }));
}

void ExtensionsDialog::refresh()
{
    if (!m_client || m_refreshPending || m_mutating) return;
    m_refreshPending = true;
    const quint64 revision = ++m_revision;
    m_client->queryValue(this, [](AppCore &core) {
        const auto *host = core.extensionHost();
        return host ? std::optional(StorageView{host->extensions(), host->secretStatus(), host->secretVaultState(), host->onlineReleaseChecks()})
                    : std::nullopt;
    }, [this, revision](Async::Result<std::optional<StorageView>> result) {
        m_refreshPending = false;
        if (revision != m_revision) { refresh(); return; }
        if (!result.ok()) { m_message->setText(result.error.message); return; }
        if (!*result.value) return;
        QString keep = std::exchange(m_requestedExtension, {});
        if (keep.isEmpty() && selected()) keep = selected()->id;
        auto &[extensions, storage, vault, onlineChecks] = **result.value;
        m_onlineChecks->setChecked(onlineChecks);
        m_onlineChecks->setEnabled(true);
        m_extensions = std::move(extensions);
        m_storageLoaded = true;
        m_vaultUnlocked = vault.unlocked;
        m_vaultOpening = vault.opening;
        m_secretBackend->setCurrentIndex(static_cast<int>(std::ranges::find(backends, storage.backend) - backends));
        m_secretBackend->setEnabled(true);
        m_secretStatus->setText(storage.backend == Backend::Passphrase ? QString() : secretStorageDescription(storage));
        m_secretStatus->setVisible(storage.backend != Backend::Passphrase);
        m_vaultStatus->setText(vaultDescription(vault, storage.backend));

        m_table->blockSignals(true);
        const int rowCount = static_cast<int>(m_extensions.size());
        if (m_table->rowCount() != rowCount) {
            m_table->setRowCount(rowCount);
        }
        int selectedRow = -1;
        for (int row = 0; row < rowCount; ++row) {
            const auto &extension = m_extensions.at(row);
            auto *nameItem = m_table->item(row, 0);
            if (!nameItem) {
                nameItem = new QTableWidgetItem(extension.name);
                QFont nf = nameItem->font();
                nf.setWeight(QFont::DemiBold);
                nameItem->setFont(nf);
                nameItem->setToolTip(extension.id);
                m_table->setItem(row, 0, nameItem);
            } else {
                if (nameItem->text() != extension.name) nameItem->setText(extension.name);
                if (nameItem->toolTip() != extension.id) nameItem->setToolTip(extension.id);
            }

            auto *verItem = m_table->item(row, 1);
            if (!verItem) {
                verItem = new QTableWidgetItem(extension.version);
                m_table->setItem(row, 1, verItem);
            } else if (verItem->text() != extension.version) {
                verItem->setText(extension.version);
            }

            const QString statusLabel = friendlyStatusLabel(extension);
            auto *statusItem = m_table->item(row, 2);
            if (!statusItem) {
                statusItem = new QTableWidgetItem(statusLabel);
                m_table->setItem(row, 2, statusItem);
            } else if (statusItem->text() != statusLabel) {
                statusItem->setText(statusLabel);
            }
            if (extension.id == keep) selectedRow = row;
        }
        const int targetRow = selectedRow >= 0 ? selectedRow : (rowCount > 0 ? 0 : -1);
        if (targetRow >= 0 && m_table->currentRow() != targetRow) {
            m_table->selectRow(targetRow);
        }
        m_table->blockSignals(false);

        m_message->setText(!m_signInMessage.isEmpty() ? m_signInMessage
            : m_extensions.isEmpty() ? QStringLiteral("No extensions are installed.")
            : QString());
        updateInspector();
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

void ExtensionsDialog::approveSelectedUpdate()
{
    const auto *entry = selected();
    if (!entry || !m_client || m_mutating) return;
    const ExtensionStatus extension = *entry;

    if (!extension.updateAvailable && !extension.reviewDigest.isEmpty()) {
        m_mutating = true;
        updateActions();
        const auto complete = [dialog = QPointer<ExtensionsDialog>(this)](QJsonObject result) {
            QMetaObject::invokeMethod(QCoreApplication::instance(), [dialog, result] {
                if (!dialog) return;
                dialog->m_mutating = false;
                if (!result.value("ok").toBool()) dialog->m_message->setText(result.value("error").toString());
                dialog->refresh();
            });
        };
        m_client->post([id = extension.id, digest = extension.reviewDigest, complete](AppCore &core) {
            if (auto *host = core.extensionHost())
                host->releaseCommand(QStringLiteral("download"), {{"id", id}, {"expected_digest", digest}}, complete);
            else complete({{"error", QStringLiteral("Extensions are unavailable.")}});
        });
        return;
    }

    QStringList grants = extension.previousOptionalGrants;
    for (const auto &cap : extension.availableOptional) {
        if (!grants.contains(cap) && defaultCheckedOptionalCapability(cap)) grants.append(cap);
    }

    m_mutating = true;
    ++m_revision;
    const bool migrateSession = extension.hasMigratableSession;
    m_message->setText(migrateSession
        ? QStringLiteral("Updating %1 and carrying over saved session…").arg(extension.name)
        : QStringLiteral("Approving update for %1…").arg(extension.name));
    updateActions();

    m_client->approveExtensionUpdate(this, extension.id, grants,
        [this, name = extension.name, migrateSession](bool ok, QString error) {
            m_mutating = false;
            if (!ok) {
                QMessageBox::warning(this, QStringLiteral("Update extension"),
                    error.isEmpty() ? QStringLiteral("Could not update %1.").arg(name) : error);
            } else {
                m_message->setText(migrateSession
                    ? QStringLiteral("Updated %1 and kept your saved session.").arg(name)
                    : QStringLiteral("Updated %1.").arg(name));
            }
            updateActions();
            refresh();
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
        layout->setContentsMargins(18, 16, 18, 16);
        layout->setSpacing(10);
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
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(10);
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
    case Pending: return QStringLiteral("Waiting for the extension's sign-in request.");
    case Finished: return QStringLiteral("Sign-in interaction finished. Checking account readiness.");
    case Cancelled: return QStringLiteral("Sign-in cancelled.");
    case TimedOut: return QStringLiteral("Sign-in timed out.");
    case Unavailable: return QStringLiteral("Native sign-in is unavailable for this connection.");
    case Failed: return QStringLiteral("The extension could not complete sign-in.");
    case Invalidated: return QStringLiteral("Sign-in ended because the extension or connection changed.");
    }
    return {};
}
} // namespace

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
    dialog->setWindowTitle(QStringLiteral("Sign in to %1").arg(view.extensionName));
    dialog->setMinimumWidth(460);
    auto *layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18, 16, 18, 16);
    layout->setSpacing(10);

    const auto addText = [dialog, layout](const QString &text, bool bold = false, bool muted = false) {
        auto *widget = new QLabel(text, dialog);
        widget->setTextFormat(Qt::PlainText);
        widget->setWordWrap(true);
        if (bold) {
            QFont f = widget->font();
            f.setWeight(QFont::DemiBold);
            f.setPointSizeF(f.pointSizeF() * 1.15);
            widget->setFont(f);
        }
        if (muted) {
            QColor m = dialog->palette().color(QPalette::WindowText);
            m.setAlphaF(0.65f);
            widget->setStyleSheet(QStringLiteral("QLabel { color: %1; }").arg(m.name(QColor::HexArgb)));
        }
        layout->addWidget(widget);
        return widget;
    };

    addText(view.extensionName, true);
    addText(QStringLiteral("Connection %1").arg(view.connectionId), false, true);
    addText(prompt.purpose);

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
        action = QStringLiteral("Continue");
    } else if (const auto *credential = std::get_if<MaskedInput>(&prompt.form)) {
        addText(credential->credential == QStringLiteral("password") ? QStringLiteral("Password")
            : credential->credential == QStringLiteral("token") ? QStringLiteral("Access token") : QStringLiteral("One-time code"));
        secret = new QLineEdit(dialog);
        secret->setEchoMode(QLineEdit::Password);
        secret->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText | Qt::ImhSensitiveData);
        layout->addWidget(secret);
        action = QStringLiteral("Submit");
    } else if (std::holds_alternative<Loopback>(prompt.form)) {
        if (prompt.waiting) addText(QStringLiteral("Waiting for the browser callback."), false, true);
        action = QStringLiteral("Wait for callback");
    } else {
        const auto *device = std::get_if<DeviceCode>(&prompt.form);
        const auto *url = std::get_if<OpenUrl>(&prompt.form);
        if (device) {
            addText(QStringLiteral("Copy or note this code before opening the browser."));
            auto *codeLbl = addText(device->code, true);
            codeLbl->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        }
        if (device || url) {
            addText(QStringLiteral("Open %1 in the browser?").arg(device ? device->url.authority() : url->url.authority()));
            action = QStringLiteral("Open browser");
            opensUrl = true;
        }
    }

    auto *acceptBtn = buttons->addButton(action, QDialogButtonBox::ActionRole);
    acceptBtn->setObjectName(QStringLiteral("extensionSignInAccept"));
    acceptBtn->setAutoDefault(false);
    acceptBtn->setEnabled(!secret && !prompt.waiting);
    if (secret) {
        auto *limit = addText(QStringLiteral("Enter valid text of at most 1,024 UTF-8 bytes."), false, true);
        limit->hide();
        connect(secret, &QLineEdit::textChanged, acceptBtn, [acceptBtn, limit](const QString &text) {
            const bool valid = validMaskedValue(text);
            acceptBtn->setEnabled(valid);
            limit->setVisible(!text.isEmpty() && !valid);
        });
    }
    connect(acceptBtn, &QPushButton::clicked, dialog, [this, dialog, choices, secret, acceptBtn, opensUrl, ticket = prompt.ticket] {
        if (!m_client || m_prompt != dialog) return;
        if (opensUrl) {
            acceptBtn->setEnabled(false);
            launchSignInUrl(ticket);
            return;
        }
        const auto value = choices ? choices->currentData().toString() : secret ? secret->text() : QString();
        if (secret) { secret->clear(); secret->setEnabled(false); }
        acceptBtn->setEnabled(false);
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
