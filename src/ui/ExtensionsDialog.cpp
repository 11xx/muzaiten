#include "ui/ExtensionsDialog.h"

#include "app/AppCore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionAuth.h"
#include "runtime/CoreClient.h"

#include <QComboBox>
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
QString secretStorageDescription(ExtensionSecretStatus status)
{
    if (status.backend == ExtensionSecretBackend::SessionMemory)
        return QStringLiteral("Memory starts empty when Muzaiten opens. Credentials last until you quit or switch to the keyring.");
    switch (status.health) {
    case ExtensionSecretHealth::Unchecked: return QStringLiteral("The OS keyring is checked when an extension requests a credential.");
    case ExtensionSecretHealth::Ready: return QStringLiteral("The OS keyring is available.");
    case ExtensionSecretHealth::Locked: return QStringLiteral("The OS keyring is locked. Unlock it in your desktop and retry.");
    case ExtensionSecretHealth::Denied: return QStringLiteral("The OS keyring denied access.");
    case ExtensionSecretHealth::Unavailable: return QStringLiteral("The OS keyring is unavailable.");
    }
    Q_UNREACHABLE();
}
}

ExtensionsDialog::ExtensionsDialog(CoreClient *client, QWidget *parent)
    : QDialog(parent), m_client(client)
{
    setWindowTitle(QStringLiteral("Extensions"));
    resize(900, 420);
    auto *layout = new QVBoxLayout(this);
    auto *trust = new QLabel(QStringLiteral("Extensions are separate local programs. They run with your permissions and are not sandboxed."), this);
    trust->setWordWrap(true);
    layout->addWidget(trust);
    m_table = new QTableWidget(0, 6, this);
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
    m_secretBackend->addItems({QStringLiteral("OS keyring"), QStringLiteral("Memory for this session")});
    m_secretBackend->setEnabled(false);
    storage->addRow(QStringLiteral("Credential storage"), m_secretBackend);
    m_secretStatus = new QLabel(this);
    m_secretStatus->setObjectName(QStringLiteral("extensionSecretStatus"));
    m_secretStatus->setWordWrap(true);
    storage->addRow(m_secretStatus);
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
    m_enable->setEnabled(extension && !m_mutating && !enabled);
    m_enable->setText(extension && extension->state == ExtensionStatus::State::NeedsApproval
        ? QStringLiteral("Approve and enable")
        : blocked ? QStringLiteral("Re-enable") : QStringLiteral("Enable"));
    m_disable->setEnabled(extension && !m_mutating && extension->state != ExtensionStatus::State::Disabled);
    m_grant->setEnabled(extension && !m_mutating && !blocked
        && std::any_of(extension->availableOptional.cbegin(), extension->availableOptional.cend(),
            [extension](const auto &cap) { return !extension->granted.contains(cap); }));
    m_connect->setEnabled(enabled && !m_mutating && extension->granted.contains(QStringLiteral("connections")));
    m_signIn->setText(m_signInOwner.isEmpty() ? QStringLiteral("Sign in…") : QStringLiteral("Cancel sign-in"));
    m_signIn->setEnabled(!m_signInOwner.isEmpty() || (enabled && !m_mutating && extension->signInAvailable));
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
        return host ? std::optional(std::pair{host->extensions(), host->secretStatus()}) : std::nullopt;
    }, [this, revision](Async::Result<std::optional<std::pair<QVector<ExtensionStatus>, ExtensionSecretStatus>>> result) {
        m_refreshPending = false;
        if (revision != m_revision) { refresh(); return; }
        if (!result.ok()) { m_message->setText(result.error.message); return; }
        const QString keep = selected() ? selected()->id : QString();
        if (!*result.value) return;
        auto &[extensions, storage] = **result.value;
        m_extensions = std::move(extensions);
        m_secretBackend->setCurrentIndex(storage.backend == ExtensionSecretBackend::Keyring ? 0 : 1);
        m_secretBackend->setEnabled(true);
        m_secretStatus->setText(secretStorageDescription(storage));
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
                item->setToolTip(column == 0 ? extension.id : values.at(column));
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
    if (!m_client || m_mutating) return;
    const auto backend = index == 0 ? ExtensionSecretBackend::Keyring : ExtensionSecretBackend::SessionMemory;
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

void ExtensionsDialog::setSelectedEnabled(bool enabled, const QStringList &grants)
{
    const auto *entry = selected();
    if (!entry || !m_client || m_mutating) return;
    const ExtensionStatus extension = *entry;
    bool acknowledgeBacklog = false;
    if (enabled) {
        const QString changed = extension.state == ExtensionStatus::State::NeedsApproval
            ? QStringLiteral("The manifest or executable changed. Approve the current program again?\n\n") : QString();
        const QString requested = grants.isEmpty() ? QString()
            : QStringLiteral("Grant protocol capability %1?\n\n").arg(grants.join(QStringLiteral(", ")));
        if (QMessageBox::warning(this, QStringLiteral("Enable extension"), changed + requested
            + QStringLiteral("Enable \"%1\"?\n\nProgram: %2\n\nThis runs unsandboxed code with your user permissions, including access to files and the network. Only enable programs you trust.")
                .arg(extension.name, extension.executable), QMessageBox::Yes | QMessageBox::Cancel,
            QMessageBox::Cancel) != QMessageBox::Yes) return;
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
    m_client->query(this, [id = extension.id, enabled, acknowledgeBacklog, grants](AppCore &core) {
        if (!core.extensionHost()) return QJsonObject{{QStringLiteral("error"), QStringLiteral("Extensions are unavailable.")}};
        const bool ok = core.extensionHost()->setEnabled(id, enabled, acknowledgeBacklog, grants);
        return QJsonObject{{QStringLiteral("ok"), ok}, {QStringLiteral("error"), core.extensionHost()->lastError()}};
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
    bool accepted = false;
    const auto cap = QInputDialog::getItem(this, QStringLiteral("Grant capability"), QStringLiteral("Optional capability:"),
        options, 0, false, &accepted);
    if (accepted) setSelectedEnabled(true, {cap});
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
