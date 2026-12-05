#include "ui/AudioAnalysisDialogs.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "runtime/CoreClient.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "ui/AsyncUiWork.h"
#include "ui/ReadFailureBanner.h"

#include <QAbstractItemView>
#include <QDialogButtonBox>
#include <QDateTime>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLocale>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QSplitter>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QVBoxLayout>

#include <cmath>
#include <utility>

namespace {

QString yesNo(bool value)
{
    return value ? QStringLiteral("Yes") : QStringLiteral("No");
}

QString countText(qint64 value)
{
    return QLocale().toString(value);
}

// Meta rows store power lowercase ("background"); display it like the menu
// labels ("Background") so both status sections read the same.
QString powerText(QString value)
{
    if (value.isEmpty()) {
        return QStringLiteral("unknown");
    }
    value[0] = value.at(0).toUpper();
    return value;
}

QLabel *valueLabel(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    label->setWordWrap(true);
    return label;
}

QTableWidgetItem *textItem(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    return item;
}

QTableWidgetItem *numericItem(qint64 value)
{
    auto *item = new QTableWidgetItem;
    item->setData(Qt::DisplayRole, value);
    item->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    return item;
}

} // namespace

AudioAnalysisStatusDialog::AudioAnalysisStatusDialog(
    const QString &featuresPath,
    std::function<AudioAnalysisData::LiveStatus()> liveStatus,
    const QString &featuresBinary,
    QWidget *parent)
    : QDialog(parent)
    , m_liveStatus(std::move(liveStatus))
{
    setWindowTitle(QStringLiteral("Analysis status"));
    resize(640, 460);

    auto *root = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    root->addLayout(form, 1);
    // The last-run section arrives asynchronously but belongs above the live
    // section, so it fills a slot reserved before the constructor adds the
    // live group and buttons.
    auto *lastSlot = new QVBoxLayout;
    root->addLayout(lastSlot);

    auto *loading = valueLabel(QStringLiteral("Loading analysis status"), this);
    form->addRow(loading);
    AsyncUiWork::run(this, [featuresPath] { return AudioAnalysisData::loadStatus(featuresPath); },
        [this, form, lastSlot, loading, featuresBinary](AudioAnalysisData::StatusSummary summary) {
            form->removeRow(loading);
    form->addRow(QStringLiteral("Features path"), valueLabel(summary.path, this));
    form->addRow(QStringLiteral("Present"), valueLabel(yesNo(summary.found), this));
    form->addRow(QStringLiteral("Readable"), valueLabel(yesNo(summary.open), this));
    if (!summary.message.isEmpty()) {
        form->addRow(QStringLiteral("Status"), valueLabel(summary.message, this));
    }
    if (summary.open) {
        const FeatureStore::Status status = summary.status;
        form->addRow(QStringLiteral("Schema version"), valueLabel(QString::number(summary.schemaVersion), this));
        QString dspVersionText = status.dspVersion.isEmpty() ? QStringLiteral("unknown") : status.dspVersion;
        if (!status.expectedDspVersion.isEmpty() && status.dspVersion != status.expectedDspVersion) {
            dspVersionText += QStringLiteral(" (this build expects %1)").arg(status.expectedDspVersion);
        }
        form->addRow(QStringLiteral("DSP version"), valueLabel(dspVersionText, this));
        form->addRow(QStringLiteral("Files"),
                     valueLabel(QStringLiteral("%1 (%2 ok, %3 failed)")
                                    .arg(countText(status.files), countText(status.ok), countText(status.failed)),
                                this));
        form->addRow(QStringLiteral("Content groups"), valueLabel(countText(status.groups), this));
        QString featuredText = countText(status.featured);
        if (status.featuredStale > 0) {
            featuredText += QStringLiteral(" (%1 stale, awaiting re-analysis)").arg(countText(status.featuredStale));
        }
        form->addRow(QStringLiteral("Featured groups"), valueLabel(featuredText, this));
        QString embeddingText = countText(status.embeddedGroups);
        if (!status.embeddingModel.isEmpty() || !status.embeddingVersion.isEmpty()) {
            embeddingText += QStringLiteral(" (%1 %2)")
                                 .arg(status.embeddingModel.isEmpty() ? QStringLiteral("unknown-model") : status.embeddingModel,
                                      status.embeddingVersion.isEmpty() ? QStringLiteral("unknown-version") : status.embeddingVersion);
        }
        form->addRow(QStringLiteral("Embedded groups"), valueLabel(embeddingText, this));
        if (!featuresBinary.isEmpty()) {
            m_providerValue = valueLabel(QStringLiteral("checking..."), this);
            form->addRow(QStringLiteral("Provider"), m_providerValue);
            fetchProviderStatus(featuresBinary, status.embeddingVersion);
        }
        form->addRow(QStringLiteral("Neighbor rows"), valueLabel(countText(status.neighborRows), this));
        if (summary.lastRun.present) {
            auto *lastGroup = new QGroupBox(QStringLiteral("Last analysis"), this);
            auto *lastForm = new QFormLayout(lastGroup);
            lastForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            lastForm->addRow(QStringLiteral("Finished"),
                             valueLabel(QLocale().toString(QDateTime::fromSecsSinceEpoch(summary.lastRun.finishedAt),
                                                           QLocale::ShortFormat),
                                        lastGroup));
            lastForm->addRow(QStringLiteral("Elapsed"),
                             valueLabel(AudioAnalysisData::spacedDuration(static_cast<qint64>(std::llround(summary.lastRun.elapsedSecs))),
                                        lastGroup));
            lastForm->addRow(QStringLiteral("Files"),
                             valueLabel(QStringLiteral("%1 scanned, %2 skipped, %3 failed")
                                            .arg(countText(summary.lastRun.scanned),
                                                 countText(summary.lastRun.skipped),
                                                 countText(summary.lastRun.failed)),
                                        lastGroup));
            lastForm->addRow(QStringLiteral("Mean per track"),
                             valueLabel(QStringLiteral("%1 ms").arg(QString::number(summary.lastRun.meanMsPerTrack, 'f', 1)),
                                        lastGroup));
            lastForm->addRow(QStringLiteral("Power"),
                             valueLabel(powerText(summary.lastRun.power), lastGroup));
            lastSlot->addWidget(lastGroup);
        }
    }

    });

    if (m_liveStatus) {
        auto *liveGroup = new QGroupBox(QStringLiteral("Current analysis"), this);
        auto *liveForm = new QFormLayout(liveGroup);
        liveForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        m_liveRunning = valueLabel(QString(), liveGroup);
        m_livePhase = valueLabel(QString(), liveGroup);
        m_liveProgress = valueLabel(QString(), liveGroup);
        m_liveRate = valueLabel(QString(), liveGroup);
        m_liveEta = valueLabel(QString(), liveGroup);
        m_liveElapsed = valueLabel(QString(), liveGroup);
        m_livePower = valueLabel(QString(), liveGroup);
        liveForm->addRow(QStringLiteral("Running"), m_liveRunning);
        liveForm->addRow(QStringLiteral("Phase"), m_livePhase);
        liveForm->addRow(QStringLiteral("Progress"), m_liveProgress);
        liveForm->addRow(QStringLiteral("Rate"), m_liveRate);
        liveForm->addRow(QStringLiteral("ETA"), m_liveEta);
        liveForm->addRow(QStringLiteral("Elapsed"), m_liveElapsed);
        liveForm->addRow(QStringLiteral("Power"), m_livePower);
        root->addWidget(liveGroup);

        m_liveTimer = new QTimer(this);
        m_liveTimer->setInterval(1000);
        connect(m_liveTimer, &QTimer::timeout, this, &AudioAnalysisStatusDialog::refreshLiveStatus);
        refreshLiveStatus();
        m_liveTimer->start();
    }

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
    root->addWidget(buttons);
}

void AudioAnalysisStatusDialog::fetchProviderStatus(const QString &featuresBinary,
                                                    const QString &storeRevision)
{
    auto *process = new QProcess(this);
    process->setProgram(featuresBinary);
    // Provider-only: a store this app reads but the helper would not (an
    // older schema) must not be reported as a missing provider.
    process->setArguments({QStringLiteral("features"), QStringLiteral("status"), QStringLiteral("--semantic-only"), QStringLiteral("--json")});
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, process, storeRevision](int exitCode, QProcess::ExitStatus exitStatus) {
        process->deleteLater();
        if (m_providerValue == nullptr) {
            return;
        }
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            m_providerValue->setText(QStringLiteral("not available (install muzaiten-features-clap)"));
            return;
        }
        const QJsonObject provider = QJsonDocument::fromJson(process->readAllStandardOutput())
                                         .object()
                                         .value(QStringLiteral("semantic")).toObject()
                                         .value(QStringLiteral("provider")).toObject();
        const QString revision = provider.value(QStringLiteral("feature_revision")).toString();
        const QString version = provider.value(QStringLiteral("provider_version")).toString();
        if (revision.isEmpty()) {
            m_providerValue->setText(QStringLiteral("not available (install muzaiten-features-clap)"));
            return;
        }
        QString text = QStringLiteral("muzaiten-features-clap %1 (%2)")
                           .arg(version.isEmpty() ? QStringLiteral("unknown-version") : version, revision);
        const QJsonArray components = provider.value(QStringLiteral("model")).toObject()
                                          .value(QStringLiteral("components")).toArray();
        if (!components.isEmpty()) {
            QStringList names;
            for (const QJsonValue &component : components) {
                names << component.toString();
            }
            text += QStringLiteral(", installed: %1").arg(names.join(QStringLiteral("+")));
        }
        // The line users need when embeddings lag behind the provider: the
        // fix is one button, so say exactly that.
        if (!storeRevision.isEmpty() && revision != storeRevision) {
            text += QStringLiteral("\nEmbeddings use %1: the next audio analysis re-embeds "
                                   "every group with the new windowing.")
                        .arg(storeRevision);
        }
        m_providerValue->setText(text);
    });
    process->start();
}

void AudioAnalysisStatusDialog::refreshLiveStatus()
{
    if (!m_liveStatus || m_liveRunning == nullptr) {
        return;
    }
    const AudioAnalysisData::LiveStatus status = m_liveStatus();
    m_liveRunning->setText(yesNo(status.running));
    if (m_livePhase != nullptr) {
        m_livePhase->setText(AudioAnalysisData::phaseLabel(status.phase));
    }
    if (status.phase == AudioAnalysisData::LiveStatus::Phase::WritingFeatures
        || status.phase == AudioAnalysisData::LiveStatus::Phase::SemanticEmbeddings
        || status.phase == AudioAnalysisData::LiveStatus::Phase::SemanticNeighbors) {
        m_liveProgress->setText(status.total > 0
                                    ? QStringLiteral("%1 / %2 groups")
                                          .arg(countText(status.analyzed), countText(status.total))
                                    : QStringLiteral("0 / 0 groups"));
    } else {
        m_liveProgress->setText(status.total > 0
                                    ? QStringLiteral("%1 / %2").arg(countText(status.analyzed), countText(status.total))
                                    : QStringLiteral("0 / 0"));
    }
    m_liveRate->setText(status.rate >= 0.0 ? QStringLiteral("%1/s").arg(QString::number(status.rate, 'f', 1))
                                           : QStringLiteral("-"));
    m_liveEta->setText(status.etaSecs.has_value() ? AudioAnalysisData::compactDuration(*status.etaSecs)
                                                  : QStringLiteral("-"));
    m_liveElapsed->setText(AudioAnalysisData::clockDuration(static_cast<qint64>(std::llround(status.elapsedSecs))));
    m_livePower->setText(status.power.isEmpty() ? QStringLiteral("-") : status.power);
}

DuplicateCopiesDialog::DuplicateCopiesDialog(LibraryReader *reader, LibraryWriter *writer, CoreClient *core,
                                             const QString &featuresPath, QWidget *parent)
    : QDialog(parent)
    , m_reader(reader)
    , m_writer(writer)
    , m_core(core)
    , m_featuresPath(featuresPath)
{
    setWindowTitle(QStringLiteral("Duplicate copies"));
    resize(980, 560);

    auto *root = new QVBoxLayout(this);
    m_failureBanner = new ReadFailureBanner(this);
    connect(m_failureBanner, &ReadFailureBanner::retryRequested, this, &DuplicateCopiesDialog::refresh);
    root->addWidget(m_failureBanner);

    m_status = new QLabel(this);
    m_status->setObjectName(QStringLiteral("DuplicateCopiesStatus"));
    m_status->setWordWrap(true);
    root->addWidget(m_status);

    auto *splitter = new QSplitter(this);
    root->addWidget(splitter, 1);

    m_groupsTable = new QTableWidget(0, 3, splitter);
    m_groupsTable->setObjectName(QStringLiteral("DuplicateGroupsTable"));
    m_groupsTable->setHorizontalHeaderLabels({
        QStringLiteral("Group"),
        QStringLiteral("Copies"),
        QStringLiteral("Best copy"),
    });
    m_groupsTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_groupsTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_groupsTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_groupsTable->verticalHeader()->setVisible(false);
    m_groupsTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_groupsTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_groupsTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    splitter->addWidget(m_groupsTable);

    m_copiesTable = new QTableWidget(0, 6, splitter);
    m_copiesTable->setObjectName(QStringLiteral("DuplicateCopiesTable"));
    m_copiesTable->setHorizontalHeaderLabels({
        QStringLiteral("Best"),
        QStringLiteral("Pinned"),
        QStringLiteral("Quality"),
        QStringLiteral("Title"),
        QStringLiteral("Artist"),
        QStringLiteral("Path"),
    });
    m_copiesTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_copiesTable->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_copiesTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_copiesTable->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_copiesTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_copiesTable->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Stretch);
    m_copiesTable->verticalHeader()->setVisible(false);
    m_copiesTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_copiesTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_copiesTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    splitter->addWidget(m_copiesTable);
    splitter->setSizes({320, 660});

    auto *actions = new QHBoxLayout;
    m_pinButton = new QPushButton(QStringLiteral("Pin selected copy"), this);
    m_pinButton->setObjectName(QStringLiteral("DuplicatePinButton"));
    m_unpinButton = new QPushButton(QStringLiteral("Unpin group"), this);
    m_unpinButton->setObjectName(QStringLiteral("DuplicateUnpinButton"));
    actions->addWidget(m_pinButton);
    actions->addWidget(m_unpinButton);
    actions->addStretch(1);
    root->addLayout(actions);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    root->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::accept);
    connect(m_groupsTable, &QTableWidget::currentCellChanged, this, [this](int row) { showGroup(row); });
    connect(m_copiesTable, &QTableWidget::currentCellChanged, this, [this]() { updateButtons(); });
    connect(m_pinButton, &QPushButton::clicked, this, &DuplicateCopiesDialog::pinSelectedCopy);
    connect(m_unpinButton, &QPushButton::clicked, this, &DuplicateCopiesDialog::unpinSelectedGroup);

    refresh();
}

bool DuplicateCopiesDialog::usesCoreOwner() const
{
    return (m_reader != nullptr && m_reader->readsLocalCatalogue())
        || (m_writer != nullptr && m_writer->usesSelectedHistory())
        || (m_core != nullptr && m_core->environment().selectedHistory);
}

void DuplicateCopiesDialog::refresh()
{
    if (!m_reader) {
        Async::Error err;
        err.kind = Async::ErrorKind::IoFault;
        err.code = Async::errorKindCode(err.kind);
        err.operation = QStringLiteral("duplicate_groups");
        err.message = QStringLiteral("Library reader is unavailable.");
        Async::recordDiagnostic(QStringLiteral("duplicate_copies"), err);
        m_failureBanner->showError(err, m_hasLoaded && !m_groups.isEmpty());
        if (!m_hasLoaded) {
            m_status->setText(err.message);
        }
        return;
    }

    const qint64 previousGroupId = selectedGroupId();
    const QString previousCopyPath = selectedCopyPath();
    const bool coreMode = usesCoreOwner();
    const QString featuresPath = m_featuresPath;
    const quint64 revision = ++m_revision;
    if (!m_hasLoaded) {
        m_status->setText(QStringLiteral("Loading duplicate copies"));
    }
    m_reader->read(this, revision, [coreMode, featuresPath](LibraryReader::Stores &stores) {
        if (!coreMode) {
            return AudioAnalysisData::loadDuplicateGroups(stores.library, stores.features, 2, 200);
        }
        if (stores.selectedCatalogue == nullptr) {
            Async::Error err;
            err.kind = Async::ErrorKind::IoFault;
            err.code = Async::errorKindCode(err.kind);
            err.operation = QStringLiteral("duplicate_groups");
            err.message = QStringLiteral("Selected Core catalogue is unavailable.");
            throw AsyncStoreRejection(std::move(err));
        }
        const auto core = muzaiten::domain::CoreStore::open(*stores.selectedCatalogue);
        if (!core) {
            throw AsyncStoreRejection(Async::errorFromCore(core.error(), QStringLiteral("duplicate_groups")));
        }
        const auto loadWith = [&](const FeatureStore &features) {
            auto loaded = AudioAnalysisData::loadDuplicateGroups(*core, stores.library, features, 2, 200);
            if (!loaded) {
                throw AsyncStoreRejection(Async::errorFromCore(loaded.error(), QStringLiteral("duplicate_groups")));
            }
            return std::move(*loaded);
        };
        if (!featuresPath.isEmpty()) {
            FeatureStore freshFeatures(featuresPath);
            return loadWith(freshFeatures);
        }
        return loadWith(stores.features);
    }, [this, revision, previousGroupId, previousCopyPath](Async::Result<QVector<AudioAnalysisData::DuplicateGroup>> result) {
        if (revision != m_revision
            || result.status == Async::Status::Canceled
            || result.status == Async::Status::Superseded) {
            return;
        }
        if (!result.ok()) {
            Async::recordDiagnostic(QStringLiteral("duplicate_copies"), result.error);
            const bool hadRows = m_hasLoaded && !m_groups.isEmpty();
            m_failureBanner->showError(result.error, hadRows);
            if (!hadRows) {
                m_status->setText(Async::formatErrorSummary(result.error));
            }
            updateButtons();
            return;
        }

        m_failureBanner->clearError();
        m_hasLoaded = true;
        m_groups = std::move(*result.value);
        m_groupsTable->setRowCount(0);
        m_copiesTable->setRowCount(0);
        m_status->setText(m_groups.isEmpty() ? QStringLiteral("No duplicate groups found.")
            : QStringLiteral("Showing up to 200 duplicate groups from %1.").arg(m_featuresPath));
        int restoreRow = -1;
        for (const auto &group : m_groups) {
            const int row = m_groupsTable->rowCount();
            m_groupsTable->insertRow(row);
            m_groupsTable->setItem(row, 0, numericItem(group.groupId));
            m_groupsTable->setItem(row, 1, numericItem(static_cast<qint64>(group.copies.size())));
            m_groupsTable->setItem(row, 2, textItem(group.bestPath));
            if (group.groupId == previousGroupId) {
                restoreRow = row;
            }
        }
        if (!m_groups.isEmpty()) {
            const int targetRow = restoreRow >= 0 ? restoreRow : 0;
            const bool blocked = m_groupsTable->blockSignals(true);
            m_groupsTable->setCurrentCell(targetRow, 0);
            m_groupsTable->blockSignals(blocked);
            showGroup(targetRow, restoreRow >= 0 ? previousCopyPath : QString{});
        }
        updateButtons();
    });
}

void DuplicateCopiesDialog::showGroup(int row, const QString &preferredCopyPath)
{
    m_copiesTable->setRowCount(0);
    if (row < 0 || static_cast<qsizetype>(row) >= m_groups.size()) {
        updateButtons();
        return;
    }

    int targetCopyRow = 0;
    const AudioAnalysisData::DuplicateGroup &group = m_groups.at(row);
    for (const AudioAnalysisData::DuplicateCopy &copy : group.copies) {
        const int copyRow = m_copiesTable->rowCount();
        m_copiesTable->insertRow(copyRow);
        auto *best = textItem(copy.best ? QStringLiteral("Best") : QString());
        best->setData(Qt::UserRole, copy.path);
        m_copiesTable->setItem(copyRow, 0, best);
        m_copiesTable->setItem(copyRow, 1, textItem(copy.pinned ? QStringLiteral("Pinned") : QString()));
        m_copiesTable->setItem(copyRow, 2, textItem(copy.qualitySummary));
        m_copiesTable->setItem(copyRow, 3, textItem(AudioAnalysisData::copyDisplayTitle(copy)));
        m_copiesTable->setItem(copyRow, 4, textItem(copy.artist));
        m_copiesTable->setItem(copyRow, 5, textItem(copy.path));
        if (!preferredCopyPath.isEmpty() && copy.path == preferredCopyPath) {
            targetCopyRow = copyRow;
        }
    }
    if (m_copiesTable->rowCount() > 0) {
        m_copiesTable->setCurrentCell(targetCopyRow, 0);
    }
    updateButtons();
}

void DuplicateCopiesDialog::pinSelectedCopy()
{
    const qint64 groupId = selectedGroupId();
    const QString path = selectedCopyPath();
    if (m_writePending || groupId < 0 || path.isEmpty()) {
        return;
    }
    if (usesCoreOwner()) {
        if (m_core == nullptr) {
            Async::Error err;
            err.kind = Async::ErrorKind::IoFault;
            err.code = Async::errorKindCode(err.kind);
            err.operation = QStringLiteral("content_group_pin");
            err.message = QStringLiteral("Selected Core owner is unavailable; legacy pin writes are disabled.");
            Async::recordDiagnostic(QStringLiteral("duplicate_copies"), err);
            m_failureBanner->showError(err, !m_groups.isEmpty());
            return;
        }
        m_writePending = true;
        updateButtons();
        m_core->editContentGroupPin(this, groupId, path, [this](Async::Result<bool> result) {
            m_writePending = false;
            if (!result.ok()) {
                Async::recordDiagnostic(QStringLiteral("duplicate_copies"), result.error);
                m_failureBanner->showError(result.error, !m_groups.isEmpty());
                updateButtons();
                return;
            }
            m_failureBanner->clearError();
            refresh();
        });
        return;
    }
    if (m_writer == nullptr) {
        return;
    }
    m_writePending = true;
    updateButtons();
    m_writer->write(this, 0, LibraryWriter::Store::Library, [groupId, path](LibraryWriter::Stores &stores, QString &error) {
        if (stores.library.setContentGroupPin(groupId, path)) return true;
        error = stores.library.lastError(); return false;
    }, [this](Async::Result<bool> result) {
        m_writePending = false;
        if (!result.ok()) {
            Async::recordDiagnostic(QStringLiteral("duplicate_copies"), result.error);
            m_failureBanner->showError(result.error, !m_groups.isEmpty());
            updateButtons();
            return;
        }
        m_failureBanner->clearError();
        refresh();
    });
}

void DuplicateCopiesDialog::unpinSelectedGroup()
{
    const qint64 groupId = selectedGroupId();
    if (m_writePending || groupId < 0) {
        return;
    }
    if (usesCoreOwner()) {
        if (m_core == nullptr) {
            Async::Error err;
            err.kind = Async::ErrorKind::IoFault;
            err.code = Async::errorKindCode(err.kind);
            err.operation = QStringLiteral("content_group_pin");
            err.message = QStringLiteral("Selected Core owner is unavailable; legacy pin writes are disabled.");
            Async::recordDiagnostic(QStringLiteral("duplicate_copies"), err);
            m_failureBanner->showError(err, !m_groups.isEmpty());
            return;
        }
        m_writePending = true;
        updateButtons();
        m_core->editContentGroupPin(this, groupId, {}, [this](Async::Result<bool> result) {
            m_writePending = false;
            if (!result.ok()) {
                Async::recordDiagnostic(QStringLiteral("duplicate_copies"), result.error);
                m_failureBanner->showError(result.error, !m_groups.isEmpty());
                updateButtons();
                return;
            }
            m_failureBanner->clearError();
            refresh();
        });
        return;
    }
    if (m_writer == nullptr) {
        return;
    }
    m_writePending = true;
    updateButtons();
    m_writer->write(this, 0, LibraryWriter::Store::Library, [groupId](LibraryWriter::Stores &stores, QString &error) {
        if (stores.library.removeContentGroupPin(groupId)) return true;
        error = stores.library.lastError(); return false;
    }, [this](Async::Result<bool> result) {
        m_writePending = false;
        if (!result.ok()) {
            Async::recordDiagnostic(QStringLiteral("duplicate_copies"), result.error);
            m_failureBanner->showError(result.error, !m_groups.isEmpty());
            updateButtons();
            return;
        }
        m_failureBanner->clearError();
        refresh();
    });
}

void DuplicateCopiesDialog::updateButtons()
{
    const qint64 groupId = selectedGroupId();
    const QString path = selectedCopyPath();
    const bool hasGroup = groupId >= 0;
    m_pinButton->setEnabled(!m_writePending && hasGroup && !path.isEmpty());
    m_unpinButton->setEnabled(!m_writePending && hasGroup);
}

qint64 DuplicateCopiesDialog::selectedGroupId() const
{
    const int row = m_groupsTable == nullptr ? -1 : m_groupsTable->currentRow();
    if (row < 0 || static_cast<qsizetype>(row) >= m_groups.size()) {
        return -1;
    }
    return m_groups.at(row).groupId;
}

QString DuplicateCopiesDialog::selectedCopyPath() const
{
    if (m_copiesTable == nullptr || m_copiesTable->currentRow() < 0) {
        return {};
    }
    const QTableWidgetItem *item = m_copiesTable->item(m_copiesTable->currentRow(), 5);
    return item == nullptr ? QString() : item->text();
}
