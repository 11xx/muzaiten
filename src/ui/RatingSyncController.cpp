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
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QTableWidget>
#include <QVBoxLayout>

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
    RatingReviewDialog(CoreClient &client, QWidget *parent)
        : QDialog(parent), core(client)
    {
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowTitle(QStringLiteral("Pending rating writes"));
        resize(850, 410);
        auto *layout = new QVBoxLayout(this);
        table = new QTableWidget(this);
        table->setColumnCount(5);
        table->setHorizontalHeaderLabels({QStringLiteral("File"), QStringLiteral("Recording"), QStringLiteral("Intended"),
            QStringLiteral("Observed"), QStringLiteral("Outcome")});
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
        auto *recent = buttons->addButton(QStringLiteral("Latest"), QDialogButtonBox::ActionRole);
        older = buttons->addButton(QStringLiteral("Older"), QDialogButtonBox::ActionRole);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        connect(apply, &QPushButton::clicked, this, [this] { resolve(true); });
        connect(retain, &QPushButton::clicked, this, [this] { resolve(false); });
        connect(recent, &QPushButton::clicked, this, [this] { request({}); });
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
        if (!error.isEmpty()) {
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
                auto *recording = new QTableWidgetItem(entry.title.isEmpty() ? id : entry.title);
                recording->setToolTip(id);
                table->setItem(row, 1, recording);
                table->setItem(row, 2, new QTableWidgetItem(entry.intended ? QString::number(*entry.intended) : QStringLiteral("Clear")));
                table->setItem(row, 3, new QTableWidgetItem(entry.observed ? QString::number(*entry.observed)
                    : entry.observedMissing ? QStringLiteral("No rating tags")
                    : entry.observation.isEmpty() ? QStringLiteral("Unconfirmed") : entry.observation));
                table->setItem(row, 4, new QTableWidgetItem(stateLabel(entry.target.state)));
                if (entry.target.id == selected) table->selectRow(row);
            }
            message->setText(rows.empty() ? QStringLiteral("No rating writes on this page") : QString{});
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
        older->setEnabled(!busy && rows.size() == 32);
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
    QPushButton *apply = nullptr, *retain = nullptr, *older = nullptr;
    std::vector<RatingReviewRow> rows;
    std::optional<std::int64_t> before;
    bool busy = false, refreshRequested = false;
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
                        rating < 0 ? QStringLiteral("Clear the recording rating for this file?")
                                   : QStringLiteral("Set the recording rating to %1 for this file?").arg(rating)),
                    QMessageBox::Ok | QMessageBox::Cancel, &window);
                confirm->setTextFormat(Qt::PlainText);
                confirm->setDefaultButton(QMessageBox::Cancel);
                confirm->setAttribute(Qt::WA_DeleteOnClose);
                connect(confirm, &QMessageBox::accepted, receiver, [receiver, current, rating, source] {
                    receiver->applyTrackRating(current, rating, source);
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
    m_window.m_core->post([receiver = QPointer(this)](AppCore &core) {
        auto &ratings = *core.ratingSyncService();
        if (!ratings.isolated()) return ratings.retryPending();
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [receiver] {
            if (receiver) (new RatingReviewDialog(*receiver->m_window.m_core, &receiver->m_window))->show();
        }, Qt::QueuedConnection);
    });
}
void RatingSyncController::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    m_window.m_core->post([artist, album, rating](AppCore &core) { core.ratingSyncService()->applyAlbumRating(artist, album, rating); });
}
