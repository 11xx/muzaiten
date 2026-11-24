#include "ui/RecoveryFolderDialog.h"

#include "app/RecoveryFolder.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "runtime/CoreClient.h"
#include "ui/CheckpointRestoreDialog.h"

#include <algorithm>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QStandardPaths>
#include <QTimer>
#include <QVBoxLayout>

using namespace Qt::StringLiterals;

namespace {

void showError(QWidget *parent, const QString &error)
{
    auto *message = new QMessageBox(QMessageBox::Warning, u"Recovery directory"_s, error, QMessageBox::Close, parent);
    message->setTextFormat(Qt::PlainText);
    message->setAttribute(Qt::WA_DeleteOnClose);
    message->open();
}

QJsonObject status(AppCore &app)
{
    auto *recovery = app.recoveryFolder();
    return recovery ? recovery->status() : QJsonObject{};
}

template<class Action>
void change(CoreClient &core, QWidget *parent, Action action, std::function<void()> accepted = {})
{
    core.queryValue(parent, [action = std::move(action)](AppCore &app) {
        auto *recovery = app.recoveryFolder();
        return recovery ? action(*recovery) : u"The selected installation is unavailable."_s;
    }, [parent, accepted = std::move(accepted)](auto result) {
        if (!result.ok()) showError(parent, u"Cannot reach the selected installation."_s);
        else if (!result.value->isEmpty()) showError(parent, *result.value);
        else if (accepted) accepted();
    });
}

void choose(CoreClient &core, QWidget *parent, const QString &path)
{
    change(core, parent, [path](RecoveryFolder &recovery) { return recovery.choose(path); }, [&core, parent] {
        if (parent->objectName() != u"recoveryFolderDialog"_s) RecoveryFolderDialog::open(core, parent);
    });
}

void chooseLocation(CoreClient &core, QWidget *parent, const QString &initial)
{
    auto *chooser = new QFileDialog(parent, u"Choose a parent directory for Muzaiten Recovery"_s, initial);
    chooser->setAttribute(Qt::WA_DeleteOnClose);
    chooser->setFileMode(QFileDialog::Directory);
    chooser->setOptions(QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
    QObject::connect(chooser, &QFileDialog::fileSelected, parent, [&core, parent](const QString &path) {
        choose(core, parent, path);
    });
    chooser->open();
}

QLabel *text(QWidget *parent)
{
    auto *label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return label;
}

QString ageString(qint64 completed)
{
    const auto minutes = std::max(qint64{0}, (QDateTime::currentMSecsSinceEpoch() - completed) / 60000);
    if (minutes < 1) return u"less than a minute ago"_s;
    if (minutes == 1) return u"1 minute ago"_s;
    if (minutes < 60) return u"%1 minutes ago"_s.arg(minutes);
    const auto hours = minutes / 60;
    if (hours == 1) return u"1 hour ago"_s;
    if (hours < 24) return u"%1 hours ago"_s.arg(hours);
    const auto days = hours / 24;
    return days == 1 ? u"1 day ago"_s : u"%1 days ago"_s.arg(days);
}

void showPoint(QLabel *label)
{
    const auto point = label->property("verifiedPoint").toJsonObject();
    if (point.isEmpty()) {
        label->setText(u"No verified point"_s);
        label->setToolTip({});
        return;
    }
    const auto completed = point.value(u"completed"_s).toString().toLongLong();
    label->setText(u"%1 (%2)\nCore %3, History %4, paired %5"_s
        .arg(QLocale().toString(QDateTime::fromMSecsSinceEpoch(completed), QLocale::ShortFormat),
            ageString(completed), point.value(u"core"_s).toString(), point.value(u"history"_s).toString(),
            point.value(u"pair"_s).toString()));
    label->setToolTip(u"%1\nSHA-256 %2"_s.arg(point.value(u"generation"_s).toString(), point.value(u"sha256"_s).toString()));
}

}

void RecoveryFolderDialog::offer(CoreClient &core, QWidget *window)
{
    core.queryValue(window, [](AppCore &app) {
        auto view = status(app);
        for (const auto &root : app.database()->scanRoots()) {
            if (root.libraryEnabled && QFileInfo(root.path).isDir()) {
                view.insert(u"music"_s, root.path);
                break;
            }
        }
        return view;
    }, [&core, window](auto result) {
        if (!result.ok() || !result.value->value(u"available"_s).toBool()
            || !result.value->value(u"decision"_s).toString().isEmpty()) return;
        const auto music = result.value->value(u"music"_s).toString(
            QStandardPaths::writableLocation(QStandardPaths::MusicLocation));
        const bool musicAvailable = !music.isEmpty() && QFileInfo(music).isDir();
        auto *prompt = new QMessageBox(QMessageBox::Question, u"Choose a recovery directory?"_s,
            u"Muzaiten can keep verified recovery points for this installation. "
            "Choose an existing directory to hold the private Muzaiten Recovery directory."_s,
            QMessageBox::NoButton, window);
        prompt->setObjectName(u"recoveryFirstChoice"_s);
        prompt->setTextFormat(Qt::PlainText);
        prompt->setAttribute(Qt::WA_DeleteOnClose);
        if (musicAvailable)
            prompt->setInformativeText(u"You can use %1. If that volume is lost or disconnected, both your music and recovery points will be unavailable."_s.arg(music));
        auto *browse = prompt->addButton(u"Choose location…"_s, QMessageBox::AcceptRole);
        auto *musicButton = musicAvailable ? prompt->addButton(u"Use music directory"_s, QMessageBox::ActionRole) : nullptr;
        auto *decline = prompt->addButton(u"No recovery directory"_s, QMessageBox::ActionRole);
        auto *later = prompt->addButton(u"Ask later"_s, QMessageBox::RejectRole);
        prompt->setEscapeButton(later);
        prompt->setDefaultButton(browse);
        QObject::connect(prompt, &QMessageBox::buttonClicked, window,
            [&core, window, browse, musicButton, decline, music](QAbstractButton *button) {
                if (button == browse) chooseLocation(core, window, {});
                if (button == musicButton) choose(core, window, music);
                if (button == decline) change(core, window, [](RecoveryFolder &recovery) { return recovery.decline(); });
            });
        prompt->open();
    });
}

void RecoveryFolderDialog::open(CoreClient &core, QWidget *window)
{
    if (auto *existing = window->findChild<QDialog *>(u"recoveryFolderDialog"_s)) {
        existing->raise();
        return;
    }
    auto *dialog = new QDialog(window);
    dialog->setObjectName(u"recoveryFolderDialog"_s);
    dialog->setWindowTitle(u"Recovery directory"_s);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto *layout = new QVBoxLayout(dialog);
    auto *form = new QFormLayout;
    layout->addLayout(form);
    auto *folder = text(dialog);
    auto *freshness = text(dialog);
    auto *point = text(dialog);
    auto *age = new QTimer(dialog);
    QObject::connect(age, &QTimer::timeout, point, [point] { showPoint(point); });
    age->start(60000);
    auto *detail = text(dialog);
    auto *exportStatus = text(dialog);
    layout->addWidget(detail);
    layout->addWidget(exportStatus);
    form->addRow(u"Directory"_s, folder);
    form->addRow(u"Status"_s, freshness);
    form->addRow(u"Last verified point"_s, point);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    layout->addWidget(buttons);
    auto *browse = buttons->addButton(u"Choose location…"_s, QDialogButtonBox::ActionRole);
    auto *decline = buttons->addButton(u"Stop automatic recovery"_s, QDialogButtonBox::ActionRole);
    auto *retry = buttons->addButton(u"Retry"_s, QDialogButtonBox::ActionRole);
    auto *cancel = buttons->addButton(u"Cancel operation"_s, QDialogButtonBox::ActionRole);
    auto *exportFile = buttons->addButton(u"Export one file…"_s, QDialogButtonBox::ActionRole);
    auto *restore = buttons->addButton(u"Restore…"_s, QDialogButtonBox::ActionRole);
    QObject::connect(exportFile, &QPushButton::clicked, dialog, [&core, dialog] {
        const auto path = QFileDialog::getSaveFileName(dialog, u"Export a recovery file"_s, {},
            u"Muzaiten recovery bundle (*.mlb)"_s, nullptr, QFileDialog::DontConfirmOverwrite);
        if (!path.isEmpty()) change(core, dialog, [path](RecoveryFolder &recovery) { return recovery.exportFile(path); });
    });
    QObject::connect(restore, &QPushButton::clicked, dialog, [dialog] {
        CheckpointRestoreDialog::open(dialog, dialog->property("recoveryPath").toString());
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    QObject::connect(browse, &QPushButton::clicked, dialog, [&core, dialog, folder] {
        chooseLocation(core, dialog, QFileInfo(folder->text()).isDir() ? QFileInfo(folder->text()).absolutePath() : QString{});
    });
    QObject::connect(decline, &QPushButton::clicked, dialog, [&core, dialog] {
        change(core, dialog, [](RecoveryFolder &recovery) { return recovery.decline(); });
    });
    QObject::connect(retry, &QPushButton::clicked, dialog, [&core] {
        core.post([](AppCore &app) { if (auto *recovery = app.recoveryFolder()) recovery->retry(); });
    });
    QObject::connect(cancel, &QPushButton::clicked, dialog, [&core] {
        core.post([](AppCore &app) { if (auto *recovery = app.recoveryFolder()) recovery->cancel(); });
    });
    const auto refresh = [&core, dialog, folder, freshness, point, detail, exportStatus, browse, decline, retry, cancel, exportFile] {
        core.queryValue(dialog, status, [=](auto result) {
            if (!result.ok()) return;
            const auto &value = *result.value;
            const auto path = value.value(u"folder"_s).toString();
            const auto error = value.value(u"error"_s).toString();
            const auto busy = value.value(u"busy"_s).toBool();
            const auto exporting = value.value(u"exporting"_s).toBool();
            const auto current = value.value(u"current"_s).toBool();
            const auto unavailable = value.value(u"unavailable"_s).toBool();
            const auto cancelled = value.value(u"cancelled"_s).toBool();
            const auto newer = value.value(u"newer"_s).toBool();
            const auto last = value.value(u"last"_s).toObject();
            dialog->setProperty("recoveryPath", path);
            folder->setText(path.isEmpty() ? u"Automatic recovery is off"_s : path);
            if (path.isEmpty()) freshness->clear();
            else if (unavailable) freshness->setText(newer ? u"Directory unavailable. Newer work is unprotected."_s : u"Directory unavailable."_s);
            else if (busy && !exporting) freshness->setText(u"Creating and verifying a recovery point…"_s);
            else if (current) freshness->setText(u"Current"_s);
            else if (cancelled) freshness->setText(newer ? u"Checkpoint cancelled. Newer work is unprotected."_s : u"Checkpoint cancelled."_s);
            else if (!error.isEmpty()) freshness->setText(newer ? u"Checkpoint failed. Newer work is unprotected."_s : u"Checkpoint failed."_s);
            else freshness->setText(newer ? u"Waiting to protect newer work"_s : u"Waiting to verify the last point"_s);
            point->setProperty("verifiedPoint", last);
            showPoint(point);
            detail->setText(error);
            exportStatus->setText(exporting ? u"Preparing and verifying a standalone file…"_s
                : value.value(u"exportMessage"_s).toString());
            exportFile->setEnabled(!busy);
            browse->setEnabled(!busy);
            decline->setEnabled(!busy && !path.isEmpty());
            retry->setEnabled(!busy && !path.isEmpty() && !current);
            cancel->setEnabled(busy);
        });
    };
    QObject::connect(&core, &CoreClient::recoveryFolderChanged, dialog, refresh);
    refresh();
    dialog->resize(650, dialog->sizeHint().height());
    dialog->open();
}
