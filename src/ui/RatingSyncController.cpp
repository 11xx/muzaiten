#include "ui/RatingSyncController.h"
#include "ui/MainWindow.h"
#include "app/AppCore.h"
#include "runtime/CoreClient.h"
#include "runtime/RatingSyncService.h"
#include "ui/TrackTable.h"
#include "ui/PlaylistView.h"
#include "ui/MusicExplorerView.h"
#include "ui/QueueStore.h"
#include "ui/PlayerBar.h"
#include "ui/StarRating.h"
#include "player/PlayerCore.h"
#include "musicdata/ReaderRules.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileInfo>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QMenu>
#include <QTreeWidget>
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
                const auto outcomeText = entry.retirementPending
                    ? QStringLiteral("Written, recovery needs attention")
                    : !entry.preservedOriginal.empty()
                        ? QStringLiteral("File changed during publication; preserved copy at %1")
                            .arg(QFile::decodeName(QByteArray::fromStdString(entry.preservedOriginal)))
                        : stateLabel(entry.target.state);
                auto *outcome = new QTableWidgetItem(outcomeText);
                if (!entry.preservedOriginal.empty()) outcome->setToolTip(outcomeText);
                table->setItem(row, 4, outcome);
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
namespace {

using namespace muzaiten::domain;

QString recordingOf(const Track &track)
{
    return track.localCatalogue ? track.localCatalogue->recording : QString();
}

QString stateText(PersonalState state)
{
    switch (state) {
    case PersonalState::Unobserved: return QStringLiteral("Never set");
    case PersonalState::Cleared: return QStringLiteral("Cleared");
    case PersonalState::Erased: return QStringLiteral("Erased");
    case PersonalState::Withheld: return QStringLiteral("Withheld");
    case PersonalState::Set: return QStringLiteral("Set");
    }
    return {};
}

QString ratingDescription(const PersonalView &view, const Track &track)
{
    const auto &active = view.active;
    auto text = active.score ? StarRating::exactText(*active.score) : stateText(active.state);
    if (active.state == PersonalState::Unobserved && track.rating0To100 >= 0)
        text += QStringLiteral(" (%1 from file)").arg(StarRating::exactText(track.rating0To100));
    return view.ratings.conflict() ? QStringLiteral("Rating conflict · %1 active").arg(text)
                                  : QStringLiteral("Rating · %1").arg(text);
}

QString activeRatingReason(RatingReason reason)
{
    switch (reason) {
    case RatingReason::OriginPreference: return QStringLiteral("The preferred origin supplied the active value.");
    case RatingReason::Time: return QStringLiteral("The most recent usable time determined the active value.");
    case RatingReason::AllCleared: return QStringLiteral("The remaining revisions have no numeric score.");
    case RatingReason::NumberOverClear: return QStringLiteral("A numeric score takes precedence among the remaining revisions.");
    case RatingReason::Highest: return QStringLiteral("The highest remaining score is active.");
    case RatingReason::Id: return QStringLiteral("The revision ID broke the tie.");
    case RatingReason::Causal:
    case RatingReason::None: return {};
    }
    return {};
}

QString preferenceDescription(const PreferenceView &view)
{
    if (view.group.conflict()) return QStringLiteral("Preference conflict");
    if (!view.value) return QStringLiteral("Preference · %1").arg(stateText(view.state));
    return *view.value == Preference::Like ? QStringLiteral("Preference · Liked") : QStringLiteral("Preference · Disliked");
}

bool sameSelection(const Track &a, const Track &b)
{
    return a.queueOccurrenceId == b.queueOccurrenceId && a.path == b.path
        && a.localCatalogue == b.localCatalogue && a.localFile == b.localFile;
}

QString headValue(const AnnotationHead &head)
{
    using namespace muzaiten::musicdata;
    if (head.state != PersonalState::Set || !head.value) return stateText(head.state);
    if (const auto *value = get<std::uint64_t>(&*head.value)) return StarRating::exactText(static_cast<int>(*value));
    if (const auto *value = get<std::string>(&*head.value))
        return *value == "like" ? QStringLiteral("Like") : QStringLiteral("Dislike");
    return stateText(head.state);
}

std::vector<std::string> annotationHeadIds(const AnnotationView &view)
{
    std::vector<std::string> ids;
    ids.reserve(view.heads.size());
    for (const auto &head : view.heads) ids.push_back(head.id);
    std::ranges::sort(ids);
    return ids;
}

} // namespace

void RatingSyncController::presentTrack(const Track &track)
{
    if (!m_window.m_core->environment().selectedHistory) return;
    const auto revision = ++m_playerRead;
    auto *bar = m_window.m_playerBar;
    if (revision == 1 || !sameSelection(track, m_presentedTrack)) bar->setPersonalControls(true);
    m_presentedTrack = track;
    auto *reader = m_window.m_libraryReader;
    reader->supersede(this, revision);
    if (recordingOf(track).isEmpty() && !track.localFile) {
        if (!track.path.isEmpty()) {
            PlayerBar::PersonalControls ui{};
            ui.rating = Rating::unset;
            ui.ratingDescription = QStringLiteral("Select the file to set a Core rating");
            ui.rate = [this, track](int value) { applyTrackRating(track, value, QStringLiteral("player_bar")); };
            bar->setPersonalControls(true, std::move(ui));
        }
        return;
    }
    reader->personalAnnotations(this, revision, recordingOf(track), track, [this, track, revision, bar](auto result) {
        if (revision != m_playerRead || !sameSelection(track, m_window.m_player->currentTrack())) return;
        if (!result.ok()) {
            bar->setPersonalControls(true);
            return;
        }
        const auto &snapshot = *result.value;
        const auto &view = *snapshot.view;
        const bool liked = view.preference.value == Preference::Like;
        const bool disliked = view.preference.value == Preference::Dislike;
        PlayerBar::PersonalControls ui{};
        ui.rating = view.active.score ? static_cast<int>(*view.active.score)
            : view.active.state == PersonalState::Unobserved ? track.rating0To100 : Rating::unset;
        ui.ratingDescription = ratingDescription(view, track);
        ui.preferenceDescription = preferenceDescription(view.preference);
        ui.detailsAction = view.ratings.conflict() ? QStringLiteral("Rating conflict")
            : view.preference.group.conflict() ? QStringLiteral("Preference conflict")
            : view.active.state == PersonalState::Withheld || view.preference.state == PersonalState::Withheld
                ? QStringLiteral("Withheld") : QStringLiteral("Details");
        if (!view.ratings.conflict()) {
            ui.rate = [this, track, snapshot](int value) {
                save(track, snapshot, {}, value, QStringLiteral("player_bar"), true);
            };
        }
        if (!view.preference.group.conflict()) {
            ui.heartAction = liked ? QStringLiteral("Clear like") : QStringLiteral("Like");
            ui.heart = [this, track, snapshot, liked] {
                save(track, snapshot, liked ? QStringLiteral("clear") : QStringLiteral("like"), -1, {}, true);
            };
            if (disliked) ui.clearDislike = [this, track, snapshot] {
                save(track, snapshot, QStringLiteral("clear"), -1, {}, true);
            };
            ui.preferenceMenu = [this, track, snapshot](QMenu &menu) {
                menu.addSection(preferenceDescription(snapshot.view->preference));
                appendPreferenceActions(menu, track, snapshot, true);
            };
        }
        ui.inspect = [this, track, snapshot] { inspect(track, snapshot); };
        bar->setPersonalControls(true, std::move(ui));
    });
}

void RatingSyncController::appendPreferenceActions(QMenu &menu, const Track &track, const Snapshot &snapshot, bool player)
{
    const auto &preference = snapshot.view->preference;
    if (preference.group.conflict()) return;
    const auto add = [&](const QString &label, const QString &value) {
        menu.addAction(label, this, [this, track, snapshot, value, player] {
            save(track, snapshot, value, -1, {}, player);
        });
    };
    if (preference.value != Preference::Like) add(QStringLiteral("♡  Like"), QStringLiteral("like"));
    if (preference.value != Preference::Dislike) add(QStringLiteral("Dislike"), QStringLiteral("dislike"));
    if (preference.value) {
        add(preference.value == Preference::Like ? QStringLiteral("Clear like") : QStringLiteral("Clear dislike"),
            QStringLiteral("clear"));
    }
}

void RatingSyncController::appendTrackPersonalMenu(QMenu &menu, const Track &track)
{
    if (!m_window.m_core->environment().selectedHistory || (recordingOf(track).isEmpty() && !track.localFile)) return;
    auto *personal = menu.addMenu(QStringLiteral("Rating && preference"));
    personal->addAction(QStringLiteral("Loading Core annotations…"))->setEnabled(false);
    m_window.m_libraryReader->personalAnnotations(personal, 1, recordingOf(track), track, [this, personal, track](auto result) {
        personal->clear();
        if (!result.ok()) {
            personal->addAction(QStringLiteral("Core annotations unavailable"))->setEnabled(false);
            return;
        }
        const auto &snapshot = *result.value;
        const auto &view = *snapshot.view;
        personal->addSection(preferenceDescription(view.preference));
        appendPreferenceActions(*personal, track, snapshot, false);
        const auto details = view.ratings.conflict() ? QStringLiteral("Rating conflict…")
            : view.preference.group.conflict() ? QStringLiteral("Preference conflict…") : QStringLiteral("Rating and preference details…");
        personal->addAction(details, this, [this, track, snapshot] { inspect(track, snapshot); });
        if (view.active.score && !view.ratings.conflict())
            personal->addAction(QStringLiteral("Clear rating"), this, [this, track, snapshot] {
                save(track, snapshot, {}, Rating::unset, QStringLiteral("track_menu"));
            });
    });
}

void RatingSyncController::appendReleaseRatingMenu(QMenu &menu, const QString &release, const QString &title)
{
    if (!m_window.m_core->environment().selectedHistory || !release.startsWith(QLatin1String("release_"))) return;
    Track display;
    display.title = title;
    auto *rating = menu.addMenu(QStringLiteral("Release rating"));
    rating->addAction(QStringLiteral("Loading Core rating…"))->setEnabled(false);
    m_window.m_libraryReader->personalAnnotations(rating, 1, release, {}, [this, rating, display](auto result) {
        rating->clear();
        if (!result.ok()) {
            rating->addAction(QStringLiteral("Core rating unavailable"))->setEnabled(false);
            return;
        }
        const auto &snapshot = *result.value;
        rating->addSection(ratingDescription(*snapshot.view, display));
        rating->addAction(snapshot.view->ratings.conflict() ? QStringLiteral("Rating conflict…") : QStringLiteral("Rating details…"),
            this, [this, display, snapshot] { inspect(display, snapshot); });
        if (!snapshot.view->ratings.conflict()) {
            for (int value = 10; value <= 100; value += 10) {
                rating->addAction(StarRating::exactText(value), this, [this, display, snapshot, value] {
                    save(display, snapshot, {}, value);
                });
            }
            if (snapshot.view->active.score) rating->addAction(QStringLiteral("Clear rating"), this, [this, display, snapshot] {
                save(display, snapshot, {}, Rating::unset);
            });
        }
    });
}

void RatingSyncController::inspect(Track track, Snapshot snapshot)
{
    auto *dialog = new QDialog(&m_window);
    dialog->setWindowTitle(QStringLiteral("Rating and preference"));
    dialog->setObjectName(QStringLiteral("personalAnnotationDetails"));
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto *layout = new QVBoxLayout(dialog);
    auto *title = new QLabel(track.title.isEmpty() ? track.filename : track.title, dialog);
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    layout->addWidget(title);

    const auto &view = *snapshot.view;
    const bool release = view.subject.starts_with("release_");
    auto *coordinate = new QLabel(QString::fromStdString(view.subject), dialog);
    coordinate->setTextFormat(Qt::PlainText);
    coordinate->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(coordinate);
    const auto section = [&](const AnnotationView &group, const QString &description, bool preference) {
        auto *status = new QLabel(description, dialog);
        status->setTextFormat(Qt::PlainText);
        layout->addWidget(status);
        if (group.heads.empty()) return;
        auto *heads = new QTreeWidget(dialog);
        heads->setRootIsDecorated(false);
        heads->setHeaderLabels({QStringLiteral("Value"), QStringLiteral("Origin"), QStringLiteral("Revision"), QStringLiteral("Subject")});
        heads->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
        heads->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
        heads->header()->setStretchLastSection(false);
        for (const auto &head : group.heads) {
            auto *item = new QTreeWidgetItem(heads, {headValue(head), QString::fromStdString(head.origin),
                QString::fromStdString(head.id), QString::fromStdString(head.key.subject)});
            item->setToolTip(1, item->text(1));
        }
        if (!group.conflict()) heads->setMaximumHeight(96);
        layout->addWidget(heads);

        if (!group.conflict()) return;
        auto *resolve = new QPushButton(preference ? QStringLiteral("Resolve preference with selected value")
                                                   : QStringLiteral("Resolve rating with selected value"), dialog);
        resolve->setEnabled(false);
        const auto selected = [heads, stored = snapshot.view, preference]() -> const AnnotationHead * {
            const int index = heads->indexOfTopLevelItem(heads->currentItem());
            if (index < 0) return nullptr;
            const auto &revisions = preference ? stored->preference.group.heads : stored->ratings.heads;
            const auto &head = revisions[index];
            return head.state == PersonalState::Set || head.state == PersonalState::Cleared ? &head : nullptr;
        };
        connect(heads, &QTreeWidget::currentItemChanged, resolve, [selected, resolve] {
            resolve->setEnabled(selected() != nullptr);
        });
        connect(resolve, &QPushButton::clicked, dialog, [this, dialog, track, snapshot, preference, selected] {
            const auto head = selected();
            if (!head) return;
            QString pref;
            int rating = Rating::unset;
            if (preference) {
                pref = head->value ? QString::fromStdString(*muzaiten::musicdata::get<std::string>(&*head->value))
                                   : QStringLiteral("clear");
            } else if (head->value) {
                rating = static_cast<int>(*muzaiten::musicdata::get<std::uint64_t>(&*head->value));
            }
            save(track, snapshot, pref, rating, QStringLiteral("conflict_resolution"));
            dialog->accept();
        });
        auto *clear = new QPushButton(preference ? QStringLiteral("Resolve by clearing preference")
                                                 : QStringLiteral("Resolve by clearing rating"), dialog);
        connect(clear, &QPushButton::clicked, dialog, [this, dialog, track, snapshot, preference] {
            save(track, snapshot, preference ? QStringLiteral("clear") : QString(), Rating::unset,
                QStringLiteral("conflict_resolution"));
            dialog->accept();
        });
        auto *actions = new QHBoxLayout;
        actions->addWidget(resolve);
        actions->addWidget(clear);
        actions->addStretch();
        layout->addLayout(actions);
    };
    if (view.ratings.conflict()) {
        const auto reason = activeRatingReason(view.active.reason);
        if (!reason.isEmpty()) layout->addWidget(new QLabel(reason, dialog));
    }
    section(view.ratings, ratingDescription(view, track), false);
    if (!release) section(view.preference.group, preferenceDescription(view.preference), true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog->resize(900, view.ratings.conflict() || view.preference.group.conflict() ? 460 : 260);
    dialog->open();
}

void RatingSyncController::save(Track track, const Snapshot &snapshot, const QString &preference, int rating,
    const QString &source, bool player)
{
    const auto subject = QString::fromStdString(snapshot.view->subject);
    auto expectedHeads = annotationHeadIds(preference.isEmpty() ? snapshot.view->ratings
                                                                : snapshot.view->preference.group);
    m_window.m_core->post([receiver = QPointer(this), track = std::move(track), subject, preference, rating, source,
                           expectedHeads = std::move(expectedHeads), player](AppCore &core) {
        const auto reply = [receiver](const QString &error) {
            if (error.isEmpty() || !receiver) return;
            QMetaObject::invokeMethod(receiver, [receiver, error] {
                if (!receiver) return;
                receiver->m_window.statusBar()->showMessage(QStringLiteral("Personal edit could not be saved. %1").arg(error), 10000);
                receiver->presentTrack(receiver->m_window.m_player->currentTrack());
            }, Qt::QueuedConnection);
        };
        const auto current = [&core, track] { return sameSelection(track, core.player()->currentTrack()); };
        if (player && !current()) return reply(QStringLiteral("The current track changed"));
        if (preference.isEmpty() && track.localFile) {
            core.ratingSyncService()->applyIsolatedRating(track, rating, [reply](RatingEditAck result) {
                reply(result.error);
            }, source, player ? std::function<bool()>(current) : std::function<bool()>(), expectedHeads, subject);
        } else {
            core.ratingSyncService()->editPersonalAnnotation(subject, preference, rating, expectedHeads,
                [reply](QString, QString error) { reply(error); });
        }
    });
}

void RatingSyncController::applyCoreRating(Track track, QString subject, int rating, const QString &source)
{
    auto *request = new QObject(this);
    m_window.m_libraryReader->personalAnnotations(request, 1, subject, track,
        [this, request, track, rating, source](auto result) {
            request->deleteLater();
            if (!result.ok()) {
                m_window.statusBar()->showMessage(QStringLiteral("Core rating unavailable. %1").arg(result.error.message), 10000);
                return;
            }
            auto &snapshot = *result.value;
            if (snapshot.view->ratings.conflict()) inspect(track, std::move(snapshot));
            else save(track, snapshot, {}, rating, source);
        });
}

void RatingSyncController::applyReleaseRating(const QString &release, int rating)
{
    if (release.startsWith(QLatin1String("release_"))) applyCoreRating({}, release, rating, {});
    else m_window.statusBar()->showMessage(QStringLiteral("Select a Core release to rate it"), 5000);
}

void RatingSyncController::applyTrackRating(const Track &track, int rating, const QString &source)
{
    if (m_window.m_core->environment().selectedHistory && (track.localFile || !recordingOf(track).isEmpty()))
        return applyCoreRating(track, recordingOf(track), rating, source);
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
