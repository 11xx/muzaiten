#include "ui/ExtensionsDialog.h"

#include "app/AppCore.h"
#include "extensions/ExtensionHost.h"
#include "runtime/CoreClient.h"

#include <QDateTime>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>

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
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    m_enable = buttons->addButton(QStringLiteral("Enable"), QDialogButtonBox::ActionRole);
    m_disable = buttons->addButton(QStringLiteral("Disable"), QDialogButtonBox::ActionRole);
    m_grant = buttons->addButton(QStringLiteral("Grant capability…"), QDialogButtonBox::ActionRole);
    m_connect = buttons->addButton(QStringLiteral("Connect"), QDialogButtonBox::ActionRole);
    m_remove = buttons->addButton(QStringLiteral("Remove connection…"), QDialogButtonBox::ActionRole);
    m_action = buttons->addButton(QStringLiteral("Run action…"), QDialogButtonBox::ActionRole);
    auto *reload = buttons->addButton(QStringLiteral("Refresh"), QDialogButtonBox::ActionRole);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(reload, &QPushButton::clicked, this, &ExtensionsDialog::refresh);
    connect(m_enable, &QPushButton::clicked, this, [this] { setSelectedEnabled(true); });
    connect(m_disable, &QPushButton::clicked, this, [this] { setSelectedEnabled(false); });
    connect(m_grant, &QPushButton::clicked, this, &ExtensionsDialog::grantOptional);
    connect(m_connect, &QPushButton::clicked, this, [this] { changeConnection(false); });
    connect(m_remove, &QPushButton::clicked, this, [this] { changeConnection(true); });
    connect(m_action, &QPushButton::clicked, this, &ExtensionsDialog::invokeSelectedAction);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &ExtensionsDialog::updateActions);
    layout->addWidget(buttons);
    auto *timer = new QTimer(this);
    timer->setInterval(2000);
    connect(timer, &QTimer::timeout, this, &ExtensionsDialog::refresh);
    timer->start();
    if (m_client) connect(m_client, &CoreClient::extensionsChanged, this, &ExtensionsDialog::refresh);
    updateActions();
    refresh();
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
        return core.extensionHost() ? core.extensionHost()->extensions() : QVector<ExtensionStatus>{};
    }, [this, revision](Async::Result<QVector<ExtensionStatus>> result) {
        m_refreshPending = false;
        if (revision != m_revision) return;
        if (!result.ok()) { m_message->setText(result.error.message); return; }
        const QString keep = selected() ? selected()->id : QString();
        m_extensions = std::move(*result.value);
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
        m_message->setText(m_extensions.isEmpty() ? QStringLiteral("No extensions are installed.")
            : QStringLiteral("Disabling keeps every undelivered report. Changed programs require approval again."));
        updateActions();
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
