#include "ui/VaultPrompt.h"

#include "extensions/ExtensionHost.h"
#include "runtime/CoreClient.h"

#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>

void openVaultPrompt(CoreClient &client, QWidget *parent, bool create, const QString &prefix)
{
    QDialog dialog(parent);
    dialog.setObjectName(prefix + QStringLiteral("VaultPrompt"));
    dialog.setWindowTitle(create ? QStringLiteral("Create passphrase vault") : QStringLiteral("Unlock passphrase vault"));
    auto *form = new QFormLayout(&dialog);
    auto *instructions = new QLabel(create
        ? QStringLiteral("Keep this passphrase somewhere safe. Credentials in the vault cannot be recovered without it.")
        : QStringLiteral("Enter this profile’s vault passphrase."), &dialog);
    instructions->setWordWrap(true);
    form->addRow(instructions);
    const auto field = [&dialog, form](const QString &label, const QString &name) {
        auto *edit = new QLineEdit(&dialog);
        edit->setObjectName(name);
        edit->setEchoMode(QLineEdit::Password);
        edit->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhNoPredictiveText | Qt::ImhSensitiveData);
        form->addRow(label, edit);
        return edit;
    };
    auto *input = field(QStringLiteral("Passphrase"), prefix + QStringLiteral("VaultPassphrase"));
    auto *confirm = create ? field(QStringLiteral("Confirm passphrase"), prefix + QStringLiteral("VaultConfirm")) : nullptr;
    auto *error = new QLabel(&dialog);
    error->setWordWrap(true);
    form->addRow(error);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, &dialog);
    auto *apply = buttons->addButton(create ? QStringLiteral("Create vault") : QStringLiteral("Unlock vault"),
                                     QDialogButtonBox::AcceptRole);
    apply->setObjectName(prefix + QStringLiteral("VaultApply"));
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(&dialog, &QDialog::finished, &dialog, [input, confirm] {
        input->setText({});
        if (confirm) confirm->setText({});
    });
    const bool scrobble = prefix == QLatin1String("scrobble");
    QObject::connect(apply, &QPushButton::clicked, &dialog, [&client, &dialog, input, confirm, error, create, scrobble] {
        auto passphrase = ExtensionSecrets::passphrase(input->text());
        const auto repeated = confirm ? ExtensionSecrets::passphrase(confirm->text()) : passphrase;
        if (!passphrase || !repeated) {
            error->setText(QStringLiteral("Enter 1 to 1,024 UTF-8 bytes of valid single-line text."));
            return;
        }
        if (passphrase->bytes != repeated->bytes) {
            error->setText(QStringLiteral("Passphrases do not match."));
            return;
        }
        client.post([create, scrobble, passphrase = std::move(passphrase)](AppCore &core) mutable {
            if (scrobble) core.scrobbleSecrets().openVault(create, std::move(passphrase));
            else if (auto *host = core.extensionHost()) host->openSecretVault(create, std::move(passphrase));
        });
        dialog.accept();
    });
    dialog.exec();
}
