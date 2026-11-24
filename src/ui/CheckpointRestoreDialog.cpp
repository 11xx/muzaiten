#include "ui/CheckpointRestoreDialog.h"

#include "app/AppPaths.h"
#include "app/StorePathChecks.h"
#include "domain/CheckpointRestore.h"
#include "domain/CheckpointSurvivor.h"
#include "musicdata/TypeId.h"
#include "ui/AsyncUiWork.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>
#include <atomic>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
namespace fs = std::filesystem;

namespace {

QString text(const std::string &value) { return QString::fromStdString(value); }

QString digest(const muzaiten::musicdata::BundleRecoveryPoint &point)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(point.digest.data()), point.digest.size()).toHex());
}

QString operation() { return text(muzaiten::musicdata::TypeId::mint("operation").format()); }

bool needsPrefixChoice(const CheckpointRecoveryPoint &point)
{
    return point.kind == CheckpointPointKind::Prefix || !point.unrecoveredSuffix.empty();
}

QString describePoint(const CheckpointRecoveryPoint &point)
{
    const auto kind = point.kind == CheckpointPointKind::Current ? u"Current in directory"_s
        : point.kind == CheckpointPointKind::Retained ? u"Retained"_s : u"Earlier prefix"_s;
    const auto &m = point.manifest;
    return u"%1 · %2 · Core %3, History %4"_s.arg(kind,
        QDateTime::fromMSecsSinceEpoch(static_cast<qint64>(m.capturedAtMs)).toString(Qt::ISODate),
        QString::number(m.cut.coreFrontier), QString::number(m.cut.historyFrontier));
}

QString describePreview(const CheckpointRestorePreview &preview)
{
    QStringList lines{u"Prior generation %1"_s.arg(text(preview.priorGeneration)),
        u"%1 listens in the installation, %2 at the recovery point, %3 after merging."_s
            .arg(preview.priorListens).arg(preview.sourceListens).arg(preview.mergedListens)};
    if (!preview.legacyAdoption.empty())
        lines << u"This creates a successor to legacy adoption %1. The prior pair keeps its edits."_s
            .arg(text(preview.legacyAdoption));
    if (preview.requiresReconciliationChoice) {
        lines << u"Installation listener %1"_s.arg(text(preview.localListener));
        lines << u"Recovery listener %1"_s.arg(preview.sourceListener
            ? text(*preview.sourceListener) : u"unknown"_s);
        for (const auto &rating : preview.ratings) {
            if (rating.linkedConflict)
                lines << u"Rating conflict for %1 (%2 competing values)"_s.arg(text(rating.subject)).arg(rating.linkedCompetingHeads);
        }
        for (const auto &preference : preview.preferences) {
            if (preference.linkedConflict)
                lines << u"Preference conflict for %1 (%2 competing values)"_s
                    .arg(text(preference.subject)).arg(preference.linkedCompetingHeads);
        }
    }
    switch (preview.genreCuration) {
    case RestoreGenreCuration::Uncaptured: break;
    case RestoreGenreCuration::KeepPrior: lines << u"Keep the installation’s genre curation."_s; break;
    case RestoreGenreCuration::UseCheckpoint: lines << u"Use genre curation from the recovery point."_s; break;
    case RestoreGenreCuration::ReplacePrior: lines << u"Replace the installation’s genre curation with the recovery point’s curation."_s; break;
    }
    return lines.join(u'\n');
}

QString describeSurvivor(const SurvivorInspectionReport &report)
{
    QString relation;
    switch (report.relation) {
    case SurvivorCutRelation::AtCut: relation = u"At the selected cut"_s; break;
    case SurvivorCutRelation::AheadOfCut: relation = u"Ahead of the selected cut"_s; break;
    case SurvivorCutRelation::BehindCut: relation = u"Behind the selected cut"_s; break;
    case SurvivorCutRelation::ConflictingLineage: relation = u"Conflicting lineage"_s; break;
    case SurvivorCutRelation::Divergent: relation = u"Diverges from the selected cut"_s; break;
    }
    const auto &s = report.summary;
    QStringList lines{relation, u"The surviving store was inspected through a closed copy. Keep the original file and its sidecars."_s,
        u"The survivor shows %1 additions, %2 disclosures, %3 changes and %4 removals."_s
            .arg(s.added).arg(s.disclosed).arg(s.changed).arg(s.removed),
        u"The survivor is missing %1 checkpoint items and holds older versions of %2."_s
            .arg(s.missingFromSurvivor).arg(s.olderInSurvivor)};
    for (const auto &reason : report.lineageMismatches) lines << text(reason);
    for (const auto &reason : report.divergenceReasons) lines << text(reason);
    for (const auto &uncertain : report.uncertainties) lines << text(uncertain.detail);
    if (s.truncated) lines << u"The change details reached the display limit."_s;
    for (const auto &change : report.changes)
        lines << u"%1 %2 %3"_s.arg(text(change.recordType), text(change.id), text(change.detail));
    return lines.join(u'\n');
}

class RestoreDialog final : public QDialog {
public:
    explicit RestoreDialog(QWidget *parent, const QString &initial);
    ~RestoreDialog() override { if (stopping) stopping->store(true); }

private:
    template<class Work, class Done>
    void run(const QString &activity, Work work, Done done)
    {
        if (stopping) return;
        stopping = std::make_shared<std::atomic_bool>();
        details->setPlainText(activity);
        updateControls();
        AsyncUiWork::run(this, [work = std::move(work), flag = stopping] {
            return work([flag] { return flag->load(); });
        }, [this, done = std::move(done)](auto result) {
            stopping.reset();
            if (result) done(std::move(*result));
            else details->setPlainText(result.error().code == CoreErrorCode::Cancelled
                ? u"Operation cancelled."_s : text(result.error().detail));
            updateControls();
        });
    }

    void discover(const QString &path);
    void updateControls();
    void pickFresh();
    void pickUsed();
    void previewUsed(const QString &destination, std::string listener = {});
    void installUsed(const QString &destination, const CheckpointRestorePreview &preview, std::string listener);
    void inspect();
    fs::path source;
    std::vector<CheckpointRecoveryPoint> points;
    std::shared_ptr<std::atomic_bool> stopping;
    QLabel *folder;
    QLabel *exact;
    QComboBox *choices;
    QCheckBox *acceptPrefix;
    QPlainTextEdit *details;
    QPushButton *browse;
    QPushButton *fresh;
    QPushButton *used;
    QPushButton *survivor;
    QPushButton *cancel;
};

RestoreDialog::RestoreDialog(QWidget *parent, const QString &initial) : QDialog(parent)
{
    setObjectName(u"checkpointRestoreDialog"_s);
    setWindowTitle(u"Restore from recovery directory"_s);
    setAttribute(Qt::WA_DeleteOnClose);
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    layout->addLayout(form);
    folder = new QLabel(this);
    folder->setTextFormat(Qt::PlainText);
    folder->setWordWrap(true);
    choices = new QComboBox(this);
    exact = new QLabel(this);
    exact->setTextFormat(Qt::PlainText);
    exact->setWordWrap(true);
    exact->setTextInteractionFlags(Qt::TextSelectableByMouse);
    form->addRow(u"Recovery directory"_s, folder);
    form->addRow(u"Verified point"_s, choices);
    form->addRow(exact);
    acceptPrefix = new QCheckBox(u"Use this earlier point and omit the later changes"_s, this);
    layout->addWidget(acceptPrefix);
    details = new QPlainTextEdit(this);
    details->setReadOnly(true);
    layout->addWidget(details);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    layout->addWidget(buttons);
    browse = buttons->addButton(u"Choose recovery directory…"_s, QDialogButtonBox::ActionRole);
    fresh = buttons->addButton(u"Restore to new installation…"_s, QDialogButtonBox::ActionRole);
    used = buttons->addButton(u"Preview existing installation…"_s, QDialogButtonBox::ActionRole);
    survivor = buttons->addButton(u"Inspect surviving store…"_s, QDialogButtonBox::ActionRole);
    cancel = buttons->addButton(u"Cancel operation"_s, QDialogButtonBox::ActionRole);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(browse, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this, u"Choose a recovery directory"_s, folder->text());
        if (!path.isEmpty()) discover(path);
    });
    connect(fresh, &QPushButton::clicked, this, [this] { pickFresh(); });
    connect(used, &QPushButton::clicked, this, [this] { pickUsed(); });
    connect(survivor, &QPushButton::clicked, this, [this] { inspect(); });
    connect(cancel, &QPushButton::clicked, this, [this] { if (stopping) stopping->store(true); });
    connect(choices, &QComboBox::currentIndexChanged, this, [this] {
        acceptPrefix->setChecked(false);
        updateControls();
    });
    connect(acceptPrefix, &QCheckBox::toggled, this, [this] { updateControls(); });
    resize(850, 460);
    updateControls();
    if (!initial.isEmpty()) discover(initial);
}

void RestoreDialog::discover(const QString &path)
{
    choices->clear();
    points.clear();
    folder->setText(path);
    source = StorePaths::absolute(path);
    run(u"Verifying recovery points…"_s, [source = source](auto stop) {
        return discoverCheckpoints(source, {}, stop, CheckpointDiscovery::IncludeEarlier);
    }, [this](CheckpointRecoveryScan result) {
        QStringList issues;
        for (auto &lineage : result.lineages) {
            if (!lineage.currentIssue.empty()) issues << text(lineage.currentIssue);
            for (auto &point : lineage.points) {
                points.push_back(std::move(point));
                choices->addItem(describePoint(points.back()));
            }
        }
        if (points.empty()) issues << u"No recovery point verified in this directory."_s;
        else issues << u"Select a verified point to inspect or restore into an isolated installation."_s;
        details->setPlainText(issues.join(u'\n'));
    });
}

void RestoreDialog::updateControls()
{
    const auto index = choices->currentIndex();
    const auto *point = index >= 0 ? &points[static_cast<std::size_t>(index)] : nullptr;
    const bool prefix = point && needsPrefixChoice(*point);
    const bool actionable = !stopping && point && (!prefix || acceptPrefix->isChecked());
    browse->setEnabled(!stopping);
    choices->setEnabled(!stopping && point);
    acceptPrefix->setVisible(prefix);
    acceptPrefix->setEnabled(!stopping);
    fresh->setEnabled(actionable);
    used->setEnabled(actionable);
    survivor->setEnabled(actionable);
    cancel->setVisible(bool(stopping));
    if (point) {
        const auto &tip = point->manifest.segments.back();
        auto identity = u"%1\n%2\nSHA-256 %3"_s.arg(text(point->manifest.lineage.installation),
            text(tip.generation), digest(tip));
        if (prefix) identity += u"\nThis point omits %1 later segments"_s.arg(point->unrecoveredSuffix.size());
        exact->setText(identity);
    } else exact->clear();
}

void RestoreDialog::pickFresh()
{
    const auto &point = points[static_cast<std::size_t>(choices->currentIndex())];
    const auto destination = QFileDialog::getSaveFileName(this, u"Name a new isolated installation directory"_s, {},
        {}, nullptr, QFileDialog::DontConfirmOverwrite);
    if (destination.isEmpty()) return;
    QString listener;
    if (point.manifest.localListener.empty()) {
        bool accepted = false;
        listener = QInputDialog::getText(this, u"Checkpoint listener"_s, u"Listener ID for this library"_s,
            QLineEdit::Normal, {}, &accepted).trimmed();
        if (!accepted || listener.isEmpty()) return;
    }
    auto question = QMessageBox::question(this, u"Restore recovery point?"_s,
        u"Create and verify a writable Core and History pair at %1? Choose this only for your own library."_s.arg(destination),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (question != QMessageBox::Yes) return;
    const RestoreCheckpoint command{source, StorePaths::absolute(destination), point.manifest.lineage,
        point.manifest.segments.back(), operation().toStdString(), listener.toStdString(), acceptPrefix->isChecked()};
    run(u"Restoring and reopening the isolated pair…"_s, [command](auto stop) {
        return restoreCheckpoint(command, {}, stop);
    }, [this, destination](const CheckpointRestoreOutcome &restored) {
        details->setPlainText(u"Reopened a writable Core and History pair at %1.\nGeneration %2"_s
            .arg(destination, text(restored.installed.installation)));
    });
}

void RestoreDialog::pickUsed()
{
    const auto destination = QFileDialog::getExistingDirectory(this, u"Choose a closed isolated installation"_s);
    if (destination.isEmpty()) return;
    const auto active = AppPaths::resolveProfile().root;
    if (!active.isEmpty() && StorePaths::absolute(destination) == StorePaths::resolvedPath(active)) {
        details->setPlainText(u"Choose a closed installation outside the running profile."_s);
        return;
    }
    previewUsed(destination);
}

void RestoreDialog::previewUsed(const QString &destination, std::string listener)
{
    const auto &point = points[static_cast<std::size_t>(choices->currentIndex())];
    const PreviewCheckpointRestore command{source, StorePaths::absolute(destination), point.manifest.lineage,
        point.manifest.segments.back(), {}, listener, acceptPrefix->isChecked()};
    run(u"Comparing the recovery point with the isolated installation…"_s, [command](auto stop) {
        return previewCheckpointRestore(command, {}, stop);
    }, [this, destination, listener = std::move(listener)](const CheckpointRestorePreview &preview) {
        details->setPlainText(describePreview(preview));
        installUsed(destination, preview, listener);
    });
}

void RestoreDialog::installUsed(const QString &destination, const CheckpointRestorePreview &preview, std::string listener)
{
    QMessageBox confirmation(QMessageBox::Question, u"Restore to the closed installation?"_s,
        u"Create a verified generation at %1 and select it for that isolated installation? The prior generation stays in place."_s
            .arg(destination), QMessageBox::Cancel, this);
    confirmation.setTextFormat(Qt::PlainText);
    confirmation.setDetailedText(describePreview(preview));
    QPushButton *link = nullptr;
    QPushButton *separate = nullptr;
    QPushButton *install = nullptr;
    QPushButton *identify = nullptr;
    if (!preview.requiresReconciliationChoice)
        install = confirmation.addButton(u"Restore generation"_s, QMessageBox::AcceptRole);
    else {
        separate = confirmation.addButton(u"Keep listeners separate and restore"_s, QMessageBox::AcceptRole);
        if (preview.linkEligible) link = confirmation.addButton(u"Link listeners and restore"_s, QMessageBox::ActionRole);
        else if (!preview.sourceListenerKnown)
            identify = confirmation.addButton(u"Identify recovery listener…"_s, QMessageBox::ActionRole);
    }
    confirmation.setDefaultButton(QMessageBox::Cancel);
    confirmation.exec();
    auto *chosen = confirmation.clickedButton();
    if (identify && chosen == identify) {
        bool accepted = false;
        const auto id = QInputDialog::getText(this, u"Checkpoint listener"_s, u"Recovery listener ID"_s,
            QLineEdit::Normal, {}, &accepted).trimmed();
        if (accepted && !id.isEmpty()) previewUsed(destination, id.toStdString());
        return;
    }
    if (!chosen || (chosen != link && chosen != separate && chosen != install)) return;
    const auto mode = chosen == link ? ListenerReconciliation::Link
        : chosen == separate ? ListenerReconciliation::KeepSeparate : ListenerReconciliation::None;
    const ActivateCheckpointRestore command{source, StorePaths::absolute(destination), preview.source, preview.point,
        preview.priorGeneration, operation().toStdString(), mode == ListenerReconciliation::Link ? listener : std::string{},
        mode, acceptPrefix->isChecked(), preview.legacyAdoption};
    run(u"Restoring and reopening the isolated pair…"_s, [command](auto stop) {
        return activateCheckpointRestore(command, {}, stop);
    }, [this, destination](const CheckpointActivationOutcome &restored) {
        details->setPlainText(u"Reopened and selected a writable pair at %1.\nGeneration %2"_s
            .arg(destination, text(restored.installed.installation)));
    });
}

void RestoreDialog::inspect()
{
    const auto &point = points[static_cast<std::size_t>(choices->currentIndex())];
    const auto path = QFileDialog::getOpenFileName(this, u"Choose a surviving Core or History database"_s);
    if (path.isEmpty()) return;
    InspectSurvivor command{StorePaths::absolute(path), {}, source, point.manifest.lineage,
        point.manifest.segments.back(), acceptPrefix->isChecked(), {}, {}, 64, 16, 16};
    run(u"Reading a closed copy of the surviving store…"_s, [command](auto stop) {
        return inspectSurvivor(command, {}, stop);
    }, [this](const SurvivorInspectionReport &report) { details->setPlainText(describeSurvivor(report)); });
}

}

void CheckpointRestoreDialog::open(QWidget *parent, const QString &recoveryFolder)
{
    auto *dialog = new RestoreDialog(parent, recoveryFolder);
    dialog->open();
}
