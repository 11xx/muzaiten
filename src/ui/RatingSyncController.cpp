#include "ui/RatingSyncController.h"
#include "ui/MainWindow.h"
#include "app/AppCore.h"
#include "runtime/CoreClient.h"
#include "runtime/RatingSyncService.h"
#include "ui/TrackTable.h"
#include "ui/PlaylistView.h"
#include "ui/MusicExplorerView.h"
#include "ui/QueueStore.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace {

using muzaiten::domain::RatingIntentState;
using muzaiten::domain::RatingReviewRow;

QString stateLabel(RatingIntentState state)
{
    using State = RatingIntentState;
    switch (state) {
    case State::Pending: return QStringLiteral("Pending");
    case State::Candidate: return QStringLiteral("Unconfirmed binding");
    case State::BindingConflict: return QStringLiteral("Conflicting binding");
    case State::Offline: return QStringLiteral("Offline");
    case State::CaptureRequired: return QStringLiteral("Read required");
    case State::Unsupported: return QStringLiteral("Preservation unavailable");
    case State::NeedsApply: return QStringLiteral("Needs Apply");
    case State::Ineligible: return QStringLiteral("Ineligible");
    case State::Superseded: return QStringLiteral("Superseded");
    case State::Cancelled: return QStringLiteral("Kept file");
    case State::Stale: return QStringLiteral("File or authorization changed");
    case State::Matching: return QStringLiteral("Already matched");
    case State::Published: return QStringLiteral("Written and verified");
    case State::Failed: return QStringLiteral("Failed, retry available");
    case State::Blocked: return QStringLiteral("Blocked by file access or metadata");
    case State::ExternalConflict: return QStringLiteral("File changed during publication");
    }
    return {};
}

class RatingReviewDialog final : public QDialog {
public:
    RatingReviewDialog(CoreClient &client, QWidget *parent, Track current = {}, bool openCopies = false)
        : QDialog(parent), core(client), track(std::move(current)), recordingReview(openCopies)
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(QStringLiteral("Pending rating writes"));
        resize(850, 410);
        auto *layout = new QVBoxLayout(this);
        table = new QTableWidget(this);
        table->setColumnCount(6);
        table->setHorizontalHeaderLabels({QStringLiteral("File"), QStringLiteral("Recording"), QStringLiteral("Intended"),
            QStringLiteral("Observed"), QStringLiteral("Outcome"), QStringLiteral("Edition or binding")});
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
        table->horizontalHeader()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
        table->verticalHeader()->hide();
        layout->addWidget(table);
        message = new QLabel(this);
        message->setWordWrap(true);
        message->setTextFormat(Qt::PlainText);
        layout->addWidget(message);

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        apply = buttons->addButton(QStringLiteral("Apply"), QDialogButtonBox::ActionRole);
        retain = buttons->addButton(QStringLiteral("Keep file"), QDialogButtonBox::ActionRole);
        recent = buttons->addButton(QStringLiteral("Latest"), QDialogButtonBox::ActionRole);
        copies = buttons->addButton(QStringLiteral("Current recording copies"), QDialogButtonBox::ActionRole);
        splitAction = buttons->addButton(QStringLiteral("Split recording match…"), QDialogButtonBox::ActionRole);
        earlierSplits = buttons->addButton(QStringLiteral("Earlier splits…"), QDialogButtonBox::ActionRole);
        older = buttons->addButton(QStringLiteral("Older"), QDialogButtonBox::ActionRole);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(apply, &QPushButton::clicked, this, [this] { resolve(true); });
        connect(retain, &QPushButton::clicked, this, [this] { resolve(false); });
        connect(recent, &QPushButton::clicked, this, [this] {
            recordingReview = false;
            request({});
        });
            connect(copies, &QPushButton::clicked, this, [this] {
            recordingReview = true;
            split.reset();
            request({});
        });
        connect(splitAction, &QPushButton::clicked, this, [this] { chooseSplit(false); });
        connect(earlierSplits, &QPushButton::clicked, this, [this] { chooseSplit(true); });
        connect(older, &QPushButton::clicked, this, [this] { request(rows.back().target.id); });
        connect(table, &QTableWidget::itemSelectionChanged, this, [this] { updateActions(); });
        connect(&core, &CoreClient::ratingQueueChanged, this, [this] {
            if (!before) request({});
        });
        updateActions();
        request({});
    }

private:
    void request(std::optional<std::int64_t> cursor)
    {
        if (busy) {
            refreshRequested = true;
            return;
        }
        busy = true;
        before = cursor;
        updateActions();
        if (recordingReview) {
            core.post([receiver = QPointer(this), track = track, recording = recording, split = split](AppCore &app) {
                app.ratingSyncService()->reviewRecording(std::move(track), std::move(recording), std::move(split),
                    [receiver](std::string id, std::vector<RatingReviewRow> result,
                        std::vector<muzaiten::domain::RatingSplitChoice> options, QString error) mutable {
                        if (!receiver) return;
                        QMetaObject::invokeMethod(receiver, [receiver, id = std::move(id), result = std::move(result),
                            options = std::move(options), error = std::move(error)]() mutable {
                            if (!receiver) return;
                            if (error.isEmpty()) {
                                receiver->recording = std::move(id);
                                receiver->splits = std::move(options);
                            }
                            receiver->populate(std::move(result), error);
                        }, Qt::QueuedConnection);
                    });
            });
            return;
        }
        core.post([receiver = QPointer(this), cursor](AppCore &app) {
            app.ratingSyncService()->review(cursor, [receiver](std::vector<RatingReviewRow> result, QString error) mutable {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, result = std::move(result), error = std::move(error)]() mutable {
                    if (receiver) receiver->populate(std::move(result), error);
                }, Qt::QueuedConnection);
            });
        });
    }

    void populate(std::vector<RatingReviewRow> result, const QString &error)
    {
        busy = false;
        setWindowTitle(!recordingReview ? QStringLiteral("Pending rating writes")
            : split ? QStringLiteral("Rating corrections") : QStringLiteral("Recording rating differences"));
        if (!error.isEmpty()) {
            rows.clear();
            splits.clear();
            table->setRowCount(0);
            message->setText(error);
        } else {
            const int previous = table->currentRow();
            const auto selected = previous >= 0 && static_cast<std::size_t>(previous) < rows.size()
                ? rows[static_cast<std::size_t>(previous)].target.id : 0;
            rows = std::move(result);
            table->clearContents();
            table->setRowCount(static_cast<int>(rows.size()));
            for (int row = 0; row < table->rowCount(); ++row) {
                const auto &entry = rows[static_cast<std::size_t>(row)];
                const auto text = QString::fromStdString(entry.path.empty() ? entry.target.file : entry.path);
                auto *file = new QTableWidgetItem(entry.path.empty() ? text : QFileInfo(text).fileName());
                file->setToolTip(text);
                table->setItem(row, 0, file);
                const auto id = QString::fromStdString(entry.recording);
                auto *recordingItem = new QTableWidgetItem(entry.title.isEmpty() ? id : entry.title);
                recordingItem->setToolTip(id);
                table->setItem(row, 1, recordingItem);
                auto *intended = new QTableWidgetItem(!entry.intendedFields.isEmpty() ? entry.intendedFields
                    : entry.intended ? QString::number(*entry.intended) : QStringLiteral("Clear"));
                intended->setToolTip(entry.intendedFields);
                table->setItem(row, 2, intended);
                auto *observed = new QTableWidgetItem(entry.observed ? QString::number(*entry.observed)
                    : entry.observedMissing ? QStringLiteral("No rating tags")
                    : entry.observation.isEmpty() ? QStringLiteral("Unconfirmed") : entry.observation);
                observed->setToolTip(entry.observation);
                table->setItem(row, 3, observed);
                table->setItem(row, 4, new QTableWidgetItem(entry.retirementPending
                    ? QStringLiteral("Written, recovery needs attention") : stateLabel(entry.target.state)));
                auto *basis = new QTableWidgetItem(entry.binding);
                basis->setToolTip(entry.binding);
                table->setItem(row, 5, basis);
                if (entry.target.id == selected) table->selectRow(row);
            }
            if (rows.empty()) {
                message->setText(!recordingReview ? QStringLiteral("No rating writes on this page")
                    : split ? QStringLiteral("No attributable file corrections")
                            : QStringLiteral("No unresolved rating differences for this recording"));
            } else {
                message->setText(recordingReview && split
                    ? QStringLiteral("Apply correction restores the prior rating fields on the selected file.") : QString{});
            }
        }
        updateActions();
        if (std::exchange(refreshRequested, false)) request(before);
    }

    void updateActions()
    {
        using State = RatingIntentState;
        const int row = table->currentRow();
        const bool selected = !busy && row >= 0 && static_cast<std::size_t>(row) < rows.size();
        const auto state = selected ? rows[static_cast<std::size_t>(row)].target.state : State::Ineligible;
        const bool resolved = state == State::Published || state == State::Matching || state == State::Superseded
            || state == State::ExternalConflict || state == State::Ineligible;
        apply->setEnabled(selected && !resolved && state != State::Pending && rows[static_cast<std::size_t>(row)].version);
        retain->setEnabled(selected && !resolved && state != State::Cancelled);
        apply->setText(recordingReview && split ? QStringLiteral("Apply correction") : QStringLiteral("Apply"));
        recent->setEnabled(!busy);
        copies->setEnabled(!busy && !track.path.isEmpty());
        older->setEnabled(!busy && !recordingReview && rows.size() == 32);
        splitAction->setEnabled(!busy && recordingReview && std::ranges::any_of(splits, [](const auto &it) { return !it.split; }));
        earlierSplits->setEnabled(!busy && recordingReview && std::ranges::any_of(splits, [](const auto &it) { return it.split; }));
    }

    void chooseSplit(bool previous)
    {
        QStringList labels;
        std::vector<std::string> links;
        for (const auto &choice : splits) {
            if (choice.split != previous) continue;
            labels.push_back(QStringLiteral("%1 ↔ %2").arg(QString::fromStdString(choice.left), QString::fromStdString(choice.right)));
            links.push_back(choice.link);
        }
        if (links.empty()) return;
        bool confirmed = false;
        const auto chosen = QInputDialog::getItem(this, previous ? QStringLiteral("Review earlier split") : QStringLiteral("Split recording match"),
            previous ? QStringLiteral("Recording pair") : QStringLiteral("Withdraw the selected recording match. File ratings are reviewed separately."),
            labels, 0, false, &confirmed);
        if (!confirmed) return;
        const auto link = links.at(static_cast<std::size_t>(labels.indexOf(chosen)));
        if (previous) {
            split = link;
            request({});
            return;
        }
        busy = true;
        updateActions();
        core.post([receiver = QPointer(this), link](AppCore &app) {
            app.ratingSyncService()->splitRecording(link, [receiver](std::string id, QString error) {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, id = std::move(id), error = std::move(error)]() mutable {
                    if (!receiver) return;
                    receiver->busy = false;
                    if (error.isEmpty()) {
                        receiver->split = std::move(id);
                        receiver->request({});
                    } else {
                        receiver->updateActions();
                        receiver->message->setText(error);
                    }
                }, Qt::QueuedConnection);
            });
        });
    }

    void resolve(bool write)
    {
        const auto &row = rows[static_cast<std::size_t>(table->currentRow())];
        busy = true;
        updateActions();
        core.post([receiver = QPointer(this), row, write](AppCore &app) {
            app.ratingSyncService()->resolve(row, write, [receiver](QString error) {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, error = std::move(error)] {
                    if (!receiver) return;
                    receiver->busy = false;
                    receiver->updateActions();
                    if (error.isEmpty()) receiver->request(receiver->before);
                    else receiver->message->setText(error);
                }, Qt::QueuedConnection);
            });
        });
    }

    CoreClient &core;
    QTableWidget *table = nullptr;
    QLabel *message = nullptr;
    QPushButton *apply = nullptr, *retain = nullptr, *older = nullptr, *recent = nullptr, *copies = nullptr;
    QPushButton *splitAction = nullptr, *earlierSplits = nullptr;
    Track track;
    std::string recording;
    std::optional<std::string> split;
    std::vector<RatingReviewRow> rows;
    std::vector<muzaiten::domain::RatingSplitChoice> splits;
    std::optional<std::int64_t> before;
    bool busy = false, refreshRequested = false, recordingReview = false;
};

}


RatingSyncController::RatingSyncController(MainWindow &window) : QObject(&window), m_window(window)
{
    connect(m_window.m_core, &CoreClient::ratingChanged, this, [this](const QString &path, int rating, bool hasUserRating) {
        m_window.m_trackTable->updateTrackRating(path, rating, hasUserRating);
        m_window.m_queueStore->updateTrackRating(path, rating, hasUserRating);
        if (m_window.m_playlistView) m_window.m_playlistView->updateTrackRating(path, rating);
        if (m_window.m_musicExplorerView) m_window.m_musicExplorerView->refreshExpandedTracks();
        m_window.refreshAlbumGrid();
    });
    connect(m_window.m_core, &CoreClient::albumRatingChanged, this, [this] { m_window.refreshAlbumGrid(); });
    connect(m_window.m_core, &CoreClient::ratingProgress, this, [this](int checked, int total) {
        m_window.statusBar()->showMessage(QStringLiteral("Rating tag sync: %1 / %2 checked").arg(checked).arg(total));
    });
    connect(m_window.m_core, &CoreClient::ratingFinished, this, [this](const RatingTagSyncSummary &summary, const QString &error) {
        m_window.statusBar()->showMessage(!error.isEmpty() ? error : QStringLiteral("Rating tag sync complete: %1 written, %2 no writable path, %3 failed")
            .arg(summary.written).arg(summary.noWritablePath).arg(summary.failed), 10000);
    });
}
RatingSyncController::~RatingSyncController() = default;
void RatingSyncController::applyTrackRating(const Track &track, int rating, const QString &source)
{
    m_window.m_core->post([track, rating, source, receiver = QPointer(this)](AppCore &core) {
        auto &ratings = *core.ratingSyncService();
        if (!ratings.isolated() || track.localFile) return ratings.applyTrackRating(track, rating, source);
        ratings.selectTrackForRating(track.path, [receiver, rating, source](Track current, QString error) {
            if (!receiver) return;
            QMetaObject::invokeMethod(receiver, [receiver, current = std::move(current), error = std::move(error), rating, source] {
                if (!receiver) return;
                auto &window = receiver->m_window;
                if (!error.isEmpty()) {
                    window.statusBar()->showMessage(error, 10000);
                    return;
                }
                auto *confirm = new QMessageBox(QMessageBox::Question, QStringLiteral("Select file for rating"),
                    QStringLiteral("%1\n%2\n%3\n\n%4").arg(current.title, current.albumTitle, current.path,
                        rating < 0 ? QStringLiteral("Clear the recording rating?")
                                   : QStringLiteral("Set the recording rating to %1?").arg(rating)),
                    QMessageBox::Ok | QMessageBox::Cancel, &window);
                confirm->setTextFormat(Qt::PlainText);
                confirm->setInformativeText(QStringLiteral("Eligible local copies may be updated."));
                confirm->setDetailedText(current.localFile->id);
                confirm->setDefaultButton(QMessageBox::Cancel);
                confirm->setAttribute(Qt::WA_DeleteOnClose);
                connect(confirm, &QMessageBox::finished, receiver, [receiver, current, rating, source](int result) {
                    if (result == QMessageBox::Ok) receiver->applyTrackRating(current, rating, source);
                });
                confirm->open();
            }, Qt::QueuedConnection);
        });
    });
}
void RatingSyncController::startRatingTagSync(const QVector<Track> &tracks, int scope)
{
    m_window.m_core->post([tracks, scope](AppCore &core) { core.ratingSyncService()->start(tracks, static_cast<RatingTagSyncRequest::Scope>(scope)); });
}
void RatingSyncController::schedulePendingRatingTagSync()
{
    m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->schedulePending(); });
}
void RatingSyncController::syncCurrentTrackRatingTags()
{
    m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->syncCurrentTrack(); });
}
void RatingSyncController::syncCurrentArtistRatingTags()
{
    const auto artist = m_window.m_currentArtist;
    m_window.m_core->post([artist](AppCore &core) { core.ratingSyncService()->syncArtist(artist); });
}
void RatingSyncController::syncAllSavedRatingTags() { m_window.m_core->post([](AppCore &core) { core.ratingSyncService()->syncAll(); }); }
void RatingSyncController::retryPendingRatingTags()
{
    m_window.m_core->post([receiver = QPointer(this), track = m_window.m_player->currentTrack()](AppCore &core) {
        auto &ratings = *core.ratingSyncService();
        if (!ratings.isolated()) return ratings.retryPending();
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [receiver, track] {
            if (receiver) (new RatingReviewDialog(*receiver->m_window.m_core, &receiver->m_window, track))->show();
        }, Qt::QueuedConnection);
    });
}
void RatingSyncController::reviewFileRatings(const Track &track)
{
    (new RatingReviewDialog(*m_window.m_core, &m_window, track, true))->show();
}

void RatingSyncController::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    m_window.m_core->post([artist, album, rating](AppCore &core) { core.ratingSyncService()->applyAlbumRating(artist, album, rating); });
}
