#include "ui/LegacyAdoptionDialog.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "app/StorePathChecks.h"
#include "domain/HistoryStore.h"
#include "musicdata/TypeId.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDialog>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QVBoxLayout>

#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

using namespace Qt::StringLiterals;

namespace {

constexpr auto receiptLimit = 1024 * 1024;

QString label(QString name)
{
    name.replace(u'_', u' ');
    if (!name.isEmpty()) name[0] = name[0].toUpper();
    return name;
}

QString disposition(const QJsonObject &report)
{
    const auto preview = report.value(u"preview"_s).toObject();
    const auto source = preview.isEmpty() ? report : preview.value(u"source"_s).toObject();
    QStringList out;
    const auto versions = source.value(u"stores"_s).toObject();
    const auto counts = source.value(u"rows"_s).toObject();
    for (auto store = versions.constBegin(); store != versions.constEnd(); ++store) {
        out << u"%1 schema %2"_s.arg(label(store.key())).arg(store.value().toInt());
        const auto rows = counts.value(store.key()).toObject();
        for (auto fact = rows.constBegin(); fact != rows.constEnd(); ++fact)
            out << u"  %1   %2"_s.arg(label(fact.key())).arg(fact.value().toInteger());
    }
    for (const auto *field : {"reopened_core", "reopened_history"}) {
        const auto reopened = report.value(QLatin1String(field)).toObject();
        if (reopened.isEmpty()) continue;
        out << QString() << label(QString::fromLatin1(field));
        for (auto fact = reopened.constBegin(); fact != reopened.constEnd(); ++fact)
            out << u"  %1   %2"_s.arg(label(fact.key())).arg(fact.value().toInteger());
    }
    const auto unresolved = preview.value(u"retained_unresolved"_s).toObject();
    if (!unresolved.isEmpty()) {
        out << QString() << u"Retained as private facts"_s;
        for (auto fact = unresolved.constBegin(); fact != unresolved.constEnd(); ++fact)
            out << u"  %1   %2"_s.arg(label(fact.key())).arg(fact.value().toInteger());
    }
    if (!preview.isEmpty())
        out << QString() << u"MPD catalogue and web playlist links stay in the original library."_s;
    const auto reasons = preview.value(u"reasons"_s).toObject();
    if (!reasons.isEmpty()) {
        out << QString() << u"Observations that need review"_s;
        for (auto item = reasons.constBegin(); item != reasons.constEnd(); ++item)
            out << u"  %1   %2"_s.arg(label(item.key())).arg(item.value().toInteger());
    }
    const auto delivery = preview.value(u"delivery"_s).toArray();
    if (!delivery.isEmpty()) {
        out << QString() << u"Delivery observations"_s;
        for (const auto &row : delivery) {
            const auto item = row.toObject();
            out << u"  %1   %2   %3"_s.arg(item.value(u"destination"_s).toString(),
                label(item.value(u"route"_s).toString())).arg(item.value(u"count"_s).toInteger());
        }
    }
    out << QString() << u"Media must be verified by the scanner before playback."_s;
    if (const auto id = report.value(u"generation"_s).toString(); !id.isEmpty())
        out << u"Prepared generation %1"_s.arg(id);
    return out.join(u'\n');
}

class Dialog final : public QDialog {
public:
    explicit Dialog(AppPaths::Profile appProfile);
    void reject() override;
private:
    enum class AdoptionState { Clear, Interrupted, Invalid };

    void browseWorkspace();
    void readReceipt();
    void run(const QString &verb, const QStringList &arguments);
    void finish(const QString &verb, int exit);
    void updateButtons();
    void action(const QString &verb);
    void openLibrary();
    QString generation() const;
    AdoptionState adoptionState() const;
    QProcessEnvironment processEnvironment(const QString &selection) const;

    AppPaths::Profile profile;
    QString workspace, media, operation, sourceDigest, preparationDigest, output, resumedDigest;
    QProcess process;
    QLabel *status, *workspaceLabel, *mediaLabel;
    QPlainTextEdit *details;
    QPushButton *inspect, *prepare, *confirm, *rollback, *resume, *reopen, *cancel, *load, *choose, *chooseMedia;
    bool reviewable = false;
    bool closing = false;
    bool reviewingResume = false;
};

Dialog::Dialog(AppPaths::Profile appProfile) : profile(std::move(appProfile))
{
    setObjectName(u"legacyAdoptionDialog"_s);
    setWindowTitle(u"Adopt legacy library"_s);
    resize(720, 600);
    auto *layout = new QVBoxLayout(this);
    auto *path = new QLabel(this->profile.installationPath(), this);
    path->setTextFormat(Qt::PlainText);
    path->setTextInteractionFlags(Qt::TextSelectableByMouse);
    path->setWordWrap(true);
    layout->addWidget(path);
    auto *fields = new QFormLayout;
    fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    choose = new QPushButton(u"Choose workspace…"_s, this);
    chooseMedia = new QPushButton(u"Choose media root…"_s, this);
    workspaceLabel = new QLabel(u"Choose a directory for the review and its receipts."_s, this);
    mediaLabel = new QLabel(u"Optional for guarded tag reads"_s, this);
    for (auto *item : {workspaceLabel, mediaLabel}) {
        item->setTextFormat(Qt::PlainText);
        item->setWordWrap(true);
        item->setTextInteractionFlags(Qt::TextSelectableByMouse);
    }
    fields->addRow(choose, workspaceLabel);
    fields->addRow(chooseMedia, mediaLabel);
    layout->addLayout(fields);
    status = new QLabel(u"Work with a closed legacy library."_s, this);
    status->setObjectName(u"legacyAdoptionStatus"_s);
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    details = new QPlainTextEdit(this);
    details->setObjectName(u"legacyAdoptionDetails"_s);
    details->setReadOnly(true);
    layout->addWidget(details, 1);
    auto *review = new QHBoxLayout;
    auto button = [this](QHBoxLayout *row, const QString &text, const QString &name) {
        auto *control = new QPushButton(text, this);
        control->setObjectName(name);
        row->addWidget(control);
        return control;
    };
    inspect = button(review, u"Inspect library"_s, u"legacyInspect"_s);
    prepare = button(review, u"Prepare review"_s, u"legacyPrepare"_s);
    load = button(review, u"Open saved review…"_s, u"legacyLoadReview"_s);
    review->addStretch(1);
    layout->addLayout(review);
    auto *actions = new QHBoxLayout;
    confirm = button(actions, u"Confirm adoption…"_s, u"legacyConfirm"_s);
    rollback = button(actions, u"Roll back…"_s, u"legacyRollback"_s);
    resume = button(actions, u"Resume adoption…"_s, u"legacyResume"_s);
    actions->addStretch(1);
    reopen = button(actions, u"Open library"_s, u"legacyReopen"_s);
    cancel = button(actions, u"Close"_s, u"legacyClose"_s);
    layout->addLayout(actions);

    connect(choose, &QPushButton::clicked, this, &Dialog::browseWorkspace);
    connect(chooseMedia, &QPushButton::clicked, this, [this] {
        const auto chosen = QFileDialog::getExistingDirectory(this, u"Choose media root"_s, media);
        if (chosen.isEmpty()) return;
        media = QFileInfo(chosen).canonicalFilePath();
        mediaLabel->setText(media);
        preparationDigest.clear();
        resumedDigest.clear();
        updateButtons();
    });
    connect(inspect, &QPushButton::clicked, this, [this] {
        sourceDigest.clear();
        preparationDigest.clear();
        resumedDigest.clear();
        run(u"inspect"_s, {u"--scratch"_s, workspace});
    });
    connect(prepare, &QPushButton::clicked, this, [this] {
        operation = QString::fromStdString(muzaiten::musicdata::TypeId::mint("operation").format());
        QStringList arguments{workspace, operation, sourceDigest};
        if (!media.isEmpty()) arguments << u"--media-root"_s << media;
        run(u"prepare"_s, arguments);
    });
    connect(load, &QPushButton::clicked, this, &Dialog::readReceipt);
    connect(confirm, &QPushButton::clicked, this, [this] { action(u"confirm"_s); });
    connect(rollback, &QPushButton::clicked, this, [this] { action(u"rollback"_s); });
    connect(resume, &QPushButton::clicked, this, [this] { action(u"resume"_s); });
    connect(reopen, &QPushButton::clicked, this, &Dialog::openLibrary);
    connect(cancel, &QPushButton::clicked, this, [this] {
        if (process.state() == QProcess::NotRunning) reject();
        else process.terminate();
    });
    connect(&process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        disconnect(&process, &QProcess::finished, this, nullptr);
        status->setText(u"Could not start the offline library tool."_s);
        updateButtons();
    });
    for (auto *control : findChildren<QPushButton *>()) control->setAutoDefault(false);
    const auto current = generation();
    const auto state = adoptionState();
    status->setText(state == AdoptionState::Interrupted
            ? u"Finish the interrupted legacy adoption before opening the library."_s
            : current.isEmpty() || state == AdoptionState::Invalid ? u"Cannot read the selected generation."_s
            : current == u"legacy"_s ? u"Legacy library selected"_s : u"Selected generation %1"_s.arg(current));
    updateButtons();
}

QProcessEnvironment Dialog::processEnvironment(const QString &selection) const
{
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert(u"MUZAITEN_STATE_ROOT"_s, profile.root);
    env.insert(u"MUZAITEN_STORE_GENERATION"_s, selection);
    env.insert(u"MUZAITEN_DATA_DIR"_s, profile.data);
    env.insert(u"MUZAITEN_STATE_DIR"_s, profile.state);
    env.insert(u"MUZAITEN_CACHE_DIR"_s, profile.cache);
    env.insert(u"MUZAITEN_CONFIG_DIR"_s, profile.config);
    return env;
}

QString Dialog::generation() const
{
    using namespace muzaiten::domain;
    const auto selected = HistoryPath::readSelectedGeneration(profile);
    if (selected) return QString::fromStdString(selected->generation.text());
    return selected.error().code == CoreErrorCode::Unopened ? u"legacy"_s : QString{};
}

Dialog::AdoptionState Dialog::adoptionState() const
{
    try {
        return StoreGeneration::interruptedLegacyAdoption(profile)
            ? AdoptionState::Interrupted : AdoptionState::Clear;
    } catch (const StoreGeneration::Refusal &) {
        return AdoptionState::Invalid;
    }
}

void Dialog::browseWorkspace()
{
    const auto parent = QFileDialog::getExistingDirectory(this, u"Choose the parent of a private review workspace"_s, workspace);
    if (parent.isEmpty()) return;
    const auto suffix = QCryptographicHash::hash(profile.installationPath().toUtf8(), QCryptographicHash::Sha256).toHex().left(12);
    const auto directory = QDir(QFileInfo(parent).canonicalFilePath()).filePath(u"muzaiten-legacy-%1"_s.arg(QString::fromLatin1(suffix)));
    const auto native = QFile::encodeName(directory);
    struct stat info{};
    if ((::mkdir(native.constData(), 0700) != 0 && errno != EEXIST) ||
        ::lstat(native.constData(), &info) != 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() ||
        (info.st_mode & 077)) {
        status->setText(u"Choose a parent with a private workspace owned by your user."_s);
        return;
    }
    workspace = directory;
    workspaceLabel->setText(directory);
    sourceDigest.clear();
    preparationDigest.clear();
    resumedDigest.clear();
    details->clear();
    updateButtons();
}

void Dialog::readReceipt()
{
    const auto chosen = QFileDialog::getOpenFileName(this, u"Open a saved legacy review"_s, workspace,
        u"Legacy preparation (legacy-preparation.json)"_s);
    if (chosen.isEmpty()) return;
    const QFileInfo leaf(chosen);
    QFile file(chosen);
    if (!leaf.isFile() || leaf.isSymLink() || !file.open(QIODevice::ReadOnly) || file.size() > receiptLimit) {
        status->setText(u"Could not read the saved review."_s);
        return;
    }
    const auto raw = file.read(receiptLimit);
    const auto report = QJsonDocument::fromJson(raw).object();
    const auto input = report.value(u"input"_s).toObject();
    const auto id = input.value(u"operation"_s).toString();
    const QFileInfo folder(leaf.absolutePath());
    if (report.value(u"schema"_s) != u"muzaiten-legacy-preparation/2"_s ||
        input.value(u"home"_s) != profile.installationPath() || leaf.fileName() != u"legacy-preparation.json"_s ||
        folder.fileName() != u"prepared-"_s + id || folder.isSymLink()) {
        status->setText(u"This review belongs to a different library or workspace."_s);
        return;
    }
    workspace = folder.absolutePath();
    workspaceLabel->setText(workspace);
    media = input.value(u"media_root"_s).toString();
    mediaLabel->setText(media.isEmpty() ? u"Optional for guarded tag reads"_s : media);
    operation = id;
    sourceDigest = input.value(u"source_digest"_s).toString();
    preparationDigest = QString::fromLatin1(QCryptographicHash::hash(raw, QCryptographicHash::Sha256).toHex());
    resumedDigest.clear();
    output = report.value(u"generation"_s).toString();
    reviewable = report.value(u"prior_selector"_s) == u"legacy"_s;
    details->setPlainText(disposition(report));
    status->setText(u"Loaded the saved review for generation %1."_s.arg(output));
    updateButtons();
}

void Dialog::run(const QString &verb, const QStringList &arguments)
{
    if (process.state() != QProcess::NotRunning) return;
    const auto ctl = QDir(QCoreApplication::applicationDirPath()).filePath(u"muzaitenctl"_s);
    if (!QFileInfo(ctl).isExecutable()) {
        status->setText(u"The matching muzaitenctl executable is unavailable."_s);
        return;
    }
    process.setProcessEnvironment(processEnvironment(u"legacy"_s));
    process.setProgram(ctl);
    process.setArguments(QStringList{u"--json"_s, u"legacy-bridge"_s, verb} + arguments);
    connect(&process, &QProcess::finished, this, [this, verb](int exit, QProcess::ExitStatus) { finish(verb, exit); },
        Qt::SingleShotConnection);
    status->setText(verb == u"inspect"_s ? u"Inspecting the closed legacy library…"_s :
        verb == u"prepare"_s ? u"Preparing and reopening the private stores…"_s : u"Checking and selecting the reviewed generation…"_s);
    process.start();
    updateButtons();
}

void Dialog::finish(const QString &verb, int exit)
{
    const auto report = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
    process.readAllStandardError();
    const bool inspectingResume = std::exchange(reviewingResume, false);
    if (closing) { QDialog::reject(); return; }
    if (exit != 0 || report.isEmpty()) {
        if (verb == u"resume"_s) resumedDigest.clear();
        QStringList errors;
        for (const auto &issue : report.value(u"issues"_s).toArray()) {
            const auto item = issue.toObject();
            const auto error = item.value(u"error"_s).toString();
            const auto owner = label(item.value(u"store"_s).toString());
            if (!error.isEmpty()) errors << (owner.isEmpty() ? error : u"%1 — %2"_s.arg(owner, error));
        }
        status->setText(exit == 130 ? u"Cancelled."_s : errors.isEmpty() ? u"Could not complete the legacy operation."_s
            : errors.join(u'\n'));
    } else if (verb == u"inspect"_s || verb == u"prepare"_s) {
        if (verb == u"inspect"_s) {
            const auto observed = report.value(u"source_digest"_s).toString();
            if (inspectingResume) {
                resumedDigest = observed;
                status->setText(observed == sourceDigest ? u"Current legacy source inspected. Resume to reopen the adopted generation."_s
                    : u"The legacy library has changes. Review this source before returning to the retained generation."_s);
            } else {
                sourceDigest = observed;
                status->setText(u"Source inspected. Prepare a review before confirming adoption."_s);
            }
        } else {
            preparationDigest = report.value(u"preparation_digest"_s).toString();
            output = report.value(u"generation"_s).toString();
            reviewable = report.value(u"reviewable"_s).toBool();
            status->setText(reviewable ? u"Review ready. Confirm when you are ready to select this generation."_s
                : u"This prepared generation cannot be confirmed against the current selection."_s);
        }
        details->setPlainText(disposition(report));
    } else {
        resumedDigest.clear();
        const auto selected = report.value(u"selected"_s).toString();
        status->setText(selected == u"legacy"_s
            ? u"Legacy library selected. Edits remain in generation %1."_s.arg(output)
            : verb == u"confirm"_s
                ? u"Library adopted. Open it and scan your music directories to verify local files for playback."_s
                : u"Generation %1 is selected. Open it to continue."_s.arg(selected));
    }
    updateButtons();
}

void Dialog::updateButtons()
{
    const bool idle = process.state() == QProcess::NotRunning;
    const auto current = generation();
    const auto state = adoptionState();
    choose->setEnabled(idle);
    chooseMedia->setEnabled(idle);
    load->setEnabled(idle);
    inspect->setEnabled(idle && !workspace.isEmpty());
    prepare->setEnabled(idle && !sourceDigest.isEmpty() && preparationDigest.isEmpty());
    const bool hasReview = idle && !preparationDigest.isEmpty() && reviewable;
    const QDir selections(QDir(profile.data).filePath(u"generations"_s));
    const bool adopted = QFileInfo(selections.filePath(u".legacy-adoption.json"_s)).isFile();
    const bool rolledBack = QFileInfo(selections.filePath(u".legacy-rollback.cbor"_s)).isFile();
    confirm->setEnabled(hasReview && !rolledBack && current == u"legacy"_s && state != AdoptionState::Invalid);
    rollback->setEnabled(hasReview && adopted && current == output && state == AdoptionState::Clear);
    resume->setEnabled(hasReview && rolledBack && current == u"legacy"_s && state == AdoptionState::Clear);
    resume->setText(resumedDigest.isEmpty() ? u"Review resume…"_s : u"Resume adoption…"_s);
    reopen->setEnabled(idle && !current.isEmpty() && state == AdoptionState::Clear);
    cancel->setText(idle ? u"Close"_s : u"Cancel operation"_s);
}

void Dialog::action(const QString &verb)
{
    if (verb == u"resume"_s && resumedDigest.isEmpty()) {
        reviewingResume = true;
        run(u"inspect"_s, {u"--scratch"_s, workspace});
        return;
    }
    const auto title = verb == u"confirm"_s ? u"Confirm legacy adoption?"_s :
        verb == u"rollback"_s ? u"Return to the legacy library?"_s : u"Resume the adopted library?"_s;
    const auto description = verb == u"rollback"_s
        ? u"Select the legacy library. Edits made after adoption stay in generation %1."_s.arg(output)
        : verb == u"resume"_s ? u"Reopen generation %1. Any changes made since rollback remain in the legacy library."_s.arg(output)
        : u"Select generation %1 after checking the reviewed source. The original library stays available. Eligible pending scrobbles can send when you reopen."_s.arg(output);
    if (QMessageBox::question(this, title, description, QMessageBox::Yes | QMessageBox::Cancel,
            QMessageBox::Cancel) != QMessageBox::Yes) return;
    QStringList arguments{workspace, operation, sourceDigest, preparationDigest, u"--prior"_s, u"legacy"_s};
    if (!media.isEmpty()) arguments << u"--media-root"_s << media;
    if (verb == u"resume"_s) arguments << u"--current-source"_s << resumedDigest;
    run(verb, arguments);
}

void Dialog::openLibrary()
{
    const auto state = adoptionState();
    const auto selected = generation();
    if (state == AdoptionState::Interrupted) {
        status->setText(u"Finish the interrupted legacy adoption before opening the library."_s);
        updateButtons();
        return;
    }
    if (state != AdoptionState::Clear || selected.isEmpty()) {
        status->setText(u"Cannot read the selected generation."_s);
        updateButtons();
        return;
    }
    QProcess application;
    application.setProcessEnvironment(processEnvironment(profile.root.isEmpty() ? QString() : selected));
    application.setProgram(QCoreApplication::applicationFilePath());
    if (application.startDetached()) accept();
    else status->setText(u"Could not launch the selected library."_s);
}

void Dialog::reject()
{
    if (process.state() != QProcess::NotRunning) {
        closing = true;
        process.terminate();
        return;
    }
    QDialog::reject();
}

}

std::unique_ptr<QDialog> LegacyAdoptionDialog::create(const AppPaths::Profile &profile)
{
    return std::make_unique<Dialog>(profile);
}

int LegacyAdoptionDialog::run(const AppPaths::Profile &profile)
{
    const auto dialog = create(profile);
    dialog->exec();
    return 0;
}
