#include "ui/RatingSyncController.h"
#include "ui/MainWindow.h"
#include "app/AppCore.h"
#include "core/MediaRef.h"
#include "core/ScanReadWitness.h"
#include "domain/CoreStore.h"
#include "runtime/CoreClient.h"
#include "runtime/RatingSyncService.h"
#include "ui/AlbumGrid.h"
#include "ui/ExtensionCatalogueView.h"
#include "ui/FileExplorerView.h"
#include "ui/TrackTable.h"
#include "ui/PlaylistView.h"
#include "ui/MusicExplorerView.h"
#include "ui/QueueStore.h"
#include "ui/PlayerBar.h"
#include "ui/SearchView.h"
#include "ui/StarRating.h"
#include "player/PlayerCore.h"
#include "musicdata/ReaderRules.h"
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QMenu>
#include <QTreeWidget>
#include <QPushButton>
#include <QStatusBar>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <vector>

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


enum class RatingSyncController::EditKind { Rating, Preference };

struct RatingSyncController::EditKey {
    QString subject;
    EditKind kind = EditKind::Rating;
    auto operator<=>(const EditKey &) const = default;
};

struct RatingSyncController::PendingValue {
    muzaiten::domain::PersonalState state = muzaiten::domain::PersonalState::Unobserved;
    int rating = Rating::unset;
    std::optional<muzaiten::domain::Preference> preference;
    bool conflict = false;
};

struct RatingSyncController::PendingState {
    static constexpr std::size_t kMaxInFlightCommits = 4;

    struct PendingEdit {
        EditKey key;
        Track track;
        QString source;
        bool isRelease = false;
        bool initialized = false;
        bool timerElapsed = false;
        bool forceCommit = false;
        bool queued = false;
        PendingValue confirmed;
        PendingValue desired;
        bool inFlight = false;
        quint64 inFlightToken = 0;
        PendingValue inFlightValue;
        std::vector<std::string> expectedHeads;
        std::shared_ptr<const muzaiten::domain::PersonalView> lastSnapshotView;
        QPointer<QTimer> debounceTimer;
        QPointer<QObject> initRequest;
        quint64 generation = 0;
    };

    struct CommittedOverlay {
        PendingValue value;
        std::vector<std::vector<std::string>> supersededHeads;
        std::vector<std::string> heads;
    };

    std::map<EditKey, PendingEdit> edits;
    std::deque<EditKey> readyQueue;
    std::size_t inFlightCount = 0;
    std::map<EditKey, CommittedOverlay> recentCommitted;
    QHash<QString, QString> fileSubjects; // localFile.id -> recording subject
    quint64 nextGeneration = 1;

    ~PendingState()
    {
        for (auto &[_, entry] : edits) {
            if (entry.debounceTimer) {
                entry.debounceTimer->stop();
                delete entry.debounceTimer;
            }
            if (entry.initRequest) {
                delete entry.initRequest;
            }
        }
    }

    static std::vector<std::string> annotationHeadIds(const muzaiten::domain::AnnotationView &view)
    {
        std::vector<std::string> ids;
        ids.reserve(view.heads.size());
        for (const auto &head : view.heads) ids.push_back(head.id);
        std::ranges::sort(ids);
        return ids;
    }

    static void recordCommittedOverlay(std::map<EditKey, CommittedOverlay> &recent, const EditKey &key,
        const PendingValue &value, const std::vector<std::string> &previousHeads, const std::vector<std::string> &newHeads)
    {
        auto it = recent.find(key);
        if (it != recent.end() && it->second.heads == previousHeads) {
            it->second.value = value;
            it->second.value.conflict = false;
            if (std::ranges::find(it->second.supersededHeads, previousHeads) == it->second.supersededHeads.end())
                it->second.supersededHeads.push_back(previousHeads);
            it->second.heads = newHeads;
            return;
        }
        CommittedOverlay overlay;
        overlay.value = value;
        overlay.value.conflict = false;
        overlay.supersededHeads.push_back(previousHeads);
        overlay.heads = newHeads;
        recent[key] = std::move(overlay);
    }

    static bool applyCommittedOverlay(std::map<EditKey, CommittedOverlay> &recent, const EditKey &key,
        const muzaiten::domain::AnnotationView &group, PendingValue &effective,
        std::vector<std::string> *effectiveHeads = nullptr)
    {
        const auto it = recent.find(key);
        if (it == recent.end()) return false;
        const auto viewHeads = annotationHeadIds(group);
        if (std::ranges::find(it->second.supersededHeads, viewHeads) != it->second.supersededHeads.end()) {
            effective = it->second.value;
            effective.conflict = false;
            if (effectiveHeads) *effectiveHeads = it->second.heads;
            return true;
        }
        recent.erase(it);
        return false;
    }

    static PendingValue valueFromView(const muzaiten::domain::PersonalView &view, EditKind kind)
    {
        if (kind == EditKind::Rating) {
            return {view.active.state,
                view.active.score ? static_cast<int>(*view.active.score) : Rating::unset,
                std::nullopt,
                view.ratings.conflict()};
        }
        return {view.preference.state,
            Rating::unset,
            view.preference.value,
            view.preference.group.conflict()};
    }

    static PendingValue valueFromInput(EditKind kind, const QString &preference, int rating)
    {
        using muzaiten::domain::PersonalState;
        using muzaiten::domain::Preference;
        if (kind == EditKind::Rating) {
            if (rating >= 0) return {PersonalState::Set, rating, std::nullopt, false};
            return {PersonalState::Cleared, Rating::unset, std::nullopt, false};
        }
        if (preference == QLatin1String("like")) return {PersonalState::Set, Rating::unset, Preference::Like, false};
        if (preference == QLatin1String("dislike")) return {PersonalState::Set, Rating::unset, Preference::Dislike, false};
        return {PersonalState::Cleared, Rating::unset, std::nullopt, false};
    }

    static QString preferenceString(const PendingValue &value)
    {
        using muzaiten::domain::PersonalState;
        using muzaiten::domain::Preference;
        if (value.state == PersonalState::Set && value.preference)
            return *value.preference == Preference::Like ? QStringLiteral("like") : QStringLiteral("dislike");
        return QStringLiteral("clear");
    }

    static bool valuesEquivalent(EditKind kind, const PendingValue &confirmed, const PendingValue &desired, int fileRating)
    {
        using muzaiten::domain::PersonalState;
        if (confirmed.conflict) return false;
        if (kind == EditKind::Rating) {
            if (desired.state == PersonalState::Set)
                return confirmed.state == PersonalState::Set && confirmed.rating == desired.rating;
            if (desired.state == PersonalState::Cleared) {
                if (confirmed.state == PersonalState::Cleared) return true;
                if (confirmed.state == PersonalState::Unobserved && fileRating < 0) return true;
                return false;
            }
            return confirmed.state == desired.state;
        }
        if (desired.state == PersonalState::Set)
            return confirmed.state == PersonalState::Set && confirmed.preference == desired.preference;
        if (desired.state == PersonalState::Cleared)
            return confirmed.state == PersonalState::Cleared || confirmed.state == PersonalState::Unobserved;
        return confirmed.state == desired.state;
    }

    static std::pair<int, bool> displayRatingFor(const PendingValue &value, int fileRating)
    {
        using muzaiten::domain::PersonalState;
        switch (value.state) {
        case PersonalState::Set:
            return {value.rating, true};
        case PersonalState::Cleared:
            return {Rating::unset, true};
        case PersonalState::Unobserved:
            return {fileRating, false};
        case PersonalState::Erased:
        case PersonalState::Withheld:
            return {Rating::unset, false};
        }
        return {Rating::unset, false};
    }
};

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

QString ratingDescriptionText(PersonalState state, std::optional<unsigned> score, bool conflict, const Track &track)
{
    auto text = score ? StarRating::exactText(static_cast<int>(*score)) : stateText(state);
    if (state == PersonalState::Unobserved && track.rating0To100 >= 0)
        text += QStringLiteral(" (%1 from file)").arg(StarRating::exactText(track.rating0To100));
    return conflict ? QStringLiteral("Rating conflict · %1 active").arg(text)
                    : QStringLiteral("Rating · %1").arg(text);
}

QString ratingDescription(const PersonalView &view, const Track &track)
{
    return ratingDescriptionText(view.active.state, view.active.score, view.ratings.conflict(), track);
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

QString preferenceDescriptionText(PersonalState state, std::optional<Preference> value, bool conflict)
{
    if (conflict) return QStringLiteral("Preference conflict");
    if (!value) return QStringLiteral("Preference · %1").arg(stateText(state));
    return *value == Preference::Like ? QStringLiteral("Preference · Liked") : QStringLiteral("Preference · Disliked");
}

QString preferenceDescription(const PreferenceView &view)
{
    return preferenceDescriptionText(view.state, view.value, view.group.conflict());
}

bool sameListingIdentity(const std::optional<TrackListingIdentity> &a,
                         const std::optional<TrackListingIdentity> &b)
{
    if (a.has_value() != b.has_value()) return false;
    if (!a) return true;
    return a->service == b->service && a->key == b->key
        && a->ownerExtension == b->ownerExtension && a->ownerAccount == b->ownerAccount
        && a->instance == b->instance && a->accountScoped == b->accountScoped;
}

bool sameSelection(const Track &a, const Track &b)
{
    return a.queueOccurrenceId == b.queueOccurrenceId && a.path == b.path
        && a.localCatalogue == b.localCatalogue && a.localFile == b.localFile
        && a.extensionConnectionId == b.extensionConnectionId
        && sameListingIdentity(a.extensionListing, b.extensionListing)
        && a.extensionListingId == b.extensionListingId;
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

QString userFacingError(const QString &error)
{
    if (error.contains(QLatin1String("Generation command queue is full"), Qt::CaseInsensitive))
        return QStringLiteral("The library is busy. Please try again.");
    QString clean = error;
    clean.replace(QChar(0x2014), QStringLiteral(" - "));
    return clean;
}

bool trackMatchesSubject(const Track &track, const QString &subject, const QHash<QString, QString> &fileSubjects)
{
    if (subject.isEmpty()) return false;
    if (track.localCatalogue) {
        if (track.localCatalogue->recording == subject
            || track.localCatalogue->canonicalRecording == subject
            || track.localCatalogue->observedRecording == subject)
            return true;
    }
    if (track.localFile) {
        if (subject == QStringLiteral("file:") + track.localFile->id) return true;
        if (const auto known = fileSubjects.value(track.localFile->id); !known.isEmpty() && known == subject)
            return true;
    }
    return false;
}

} // namespace

RatingSyncController::RatingSyncController(MainWindow &window)
    : QObject(&window), m_window(window), m_pending(std::make_unique<PendingState>())
{
    connect(m_window.m_core, &CoreClient::ratingChanged, this, [this](const QString &path, int rating, bool hasUserRating) {
        const bool coreMode = bool(m_window.m_core->environment().selectedHistory);
        // Never let an older committed edit overwrite a newer optimistic rating
        // that is still debouncing or awaiting a follow-up commit.
        for (const auto &[key, entry] : m_pending->edits) {
            if (key.kind == EditKind::Rating && !entry.isRelease && !path.isEmpty() && entry.track.path == path)
                return;
        }
        m_window.m_trackTable->updateTrackRating(path, rating, hasUserRating);
        m_window.m_queueStore->updateTrackRating(path, rating, hasUserRating, /*useFileFallback=*/!coreMode);
        if (m_window.m_playlistView) m_window.m_playlistView->updateTrackRating(path, rating);
        if (m_window.m_musicExplorerView) m_window.m_musicExplorerView->updateTrackRating(path, rating, hasUserRating);
        if (m_window.m_libraryFileExplorer)
            m_window.m_libraryFileExplorer->updateTrackRating(path, rating, hasUserRating, /*useFileFallback=*/!coreMode);
        if (m_window.m_freeRoamFileExplorer)
            m_window.m_freeRoamFileExplorer->updateTrackRating(path, rating, hasUserRating, /*useFileFallback=*/!coreMode);
        if (m_window.m_searchView)
            m_window.m_searchView->updateTrackRating(path, rating, {}, /*persistCache=*/true);
        if (m_window.m_catalogueView)
            m_window.m_catalogueView->updateTrackRating(path, {}, rating, hasUserRating);
        if (!m_window.browsingLocalCatalogue()) m_window.refreshAlbumGrid(false);
    });
    connect(m_window.m_core, &CoreClient::albumRatingChanged, this, [this] { m_window.refreshAlbumGrid(); });
    connect(m_window.m_core, &CoreClient::coreRatingsChanged, this, [this] {
        if (!m_window.browsingLocalCatalogue()) return;
        m_window.refreshAlbumGrid(false);
        if (m_window.m_musicExplorerView) m_window.m_musicExplorerView->refreshExpandedTracks();
    });
    connect(m_window.m_core, &CoreClient::ratingProgress, this, [this](int checked, int total) {
        m_window.statusBar()->showMessage(QStringLiteral("Rating tag sync: %1 / %2 checked").arg(checked).arg(total));
    });
    connect(m_window.m_core, &CoreClient::ratingFinished, this, [this](const RatingTagSyncSummary &summary, const QString &error) {
        m_window.statusBar()->showMessage(!error.isEmpty() ? error : QStringLiteral("Rating tag sync complete: %1 written, %2 no writable path, %3 failed")
            .arg(summary.written).arg(summary.noWritablePath).arg(summary.failed), 10000);
    });
}
RatingSyncController::~RatingSyncController() = default;

void RatingSyncController::setEditDebounceMs(int ms)
{
    m_debounceMs = std::max(0, ms);
}

bool RatingSyncController::hasPendingEdits() const
{
    return !m_pending->edits.empty();
}

void RatingSyncController::applyOptimisticRating(Track &track) const
{
    if (m_pending->edits.empty()) return;
    const auto routing = m_window.m_core ? m_window.m_core->serviceRouting() : nullptr;
    for (const auto &[key, entry] : m_pending->edits) {
        if (key.kind != EditKind::Rating || entry.isRelease) continue;
        bool match = trackMatchesSubject(track, key.subject, m_pending->fileSubjects);
        if (!match && !track.path.isEmpty() && track.path == entry.track.path) {
            if (track.hasServiceSource() || entry.track.hasServiceSource()) {
                if (!track.localCatalogue) {
                    const auto trackOwner = extensionTrackOwnerKey(track, routing.get());
                    const auto entryOwner = extensionTrackOwnerKey(entry.track, routing.get());
                    match = trackOwner && entryOwner && *trackOwner == *entryOwner;
                }
            } else {
                match = true;
            }
        }
        if (!match) continue;
        const auto [displayed, hasUser] = PendingState::displayRatingFor(entry.desired, track.rating0To100);
        track.effectiveRating0To100 = displayed;
        track.hasUserRating = hasUser;
        return;
    }
}

void RatingSyncController::applyOptimisticRatings(QVector<Track> &tracks) const
{
    if (m_pending->edits.empty()) return;
    for (Track &track : tracks) applyOptimisticRating(track);
}

void RatingSyncController::applyOptimisticReleaseRatings(QVector<Album> &albums) const
{
    if (m_pending->edits.empty()) return;
    for (Album &album : albums) {
        const auto &releaseKey = album.browseId.startsWith(QLatin1String("release_"))
            ? album.browseId : album.selectionKey();
        if (releaseKey.isEmpty()) continue;
        const auto it = m_pending->edits.find({releaseKey, EditKind::Rating});
        if (it == m_pending->edits.end() || !it->second.isRelease) continue;
        const auto [displayed, _] = PendingState::displayRatingFor(it->second.desired, album.averageRating0To100);
        album.effectiveRating0To100 = displayed;
        album.hasUserRating = it->second.desired.state == PersonalState::Set;
    }
}

void RatingSyncController::presentTrack(const Track &track)
{
    presentTrackInternal(track, false);
}

void RatingSyncController::presentTrackInternal(const Track &track, bool keepExistingControls)
{
    if (!m_window.m_core->environment().selectedHistory) return;
    const auto revision = ++m_playerRead;
    auto *bar = m_window.m_playerBar;
    const bool selectionChanged = !sameSelection(track, m_presentedTrack);
    if (selectionChanged) m_presentedSnapshot.reset();
    if (!keepExistingControls && (revision == 1 || selectionChanged)) bar->setPersonalControls(true);
    m_presentedTrack = track;
    auto *reader = m_window.m_libraryReader;
    reader->supersede(this, revision);
    if (recordingOf(track).isEmpty() && !track.localFile) {
        if (track.hasServiceSource()) {
            reader->personalAnnotations(this, revision, {}, track, [this, track, revision, bar](auto result) {
                if (revision != m_playerRead || !sameSelection(track, m_window.m_player->currentTrack())) return;
                if (result.ok()) {
                    m_presentedSnapshot = *result.value;
                    applyPresentedControls();
                    return;
                }
                m_presentedSnapshot.reset();
                PlayerBar::PersonalControls ui{};
                ui.rating = Rating::unset;
                ui.ratingDescription = QStringLiteral("Rate this track");
                ui.preferenceDescription = QStringLiteral("Preference not set");
                ui.heartAction = QStringLiteral("Like");
                ui.rate = [this, track](int value) { applyTrackRating(track, value, QStringLiteral("player_bar")); };
                auto applyPref = [this, track](const QString &pref) {
                    m_window.m_core->admitExtensionTracks(this, {track},
                        [this, receiver = QPointer(this), pref](AppCore::LocalFileAdmissionResult admitted) {
                            if (!receiver || admitted.items.isEmpty() || !admitted.items.front().track) return;
                            const Track t = *admitted.items.front().track;
                            const QString rec = recordingOf(t);
                            if (rec.isEmpty()) return;
                            enqueueEdit(t, rec, /*isPreference=*/true, /*isRelease=*/false, pref, -1,
                                QStringLiteral("player_bar"), {}, true);
                            presentTrackInternal(t, true);
                        });
                };
                ui.heart = [applyPref] { applyPref(QStringLiteral("like")); };
                ui.preferenceMenu = [applyPref](QMenu &menu) {
                    menu.addAction(QStringLiteral("Like"), [applyPref] { applyPref(QStringLiteral("like")); });
                    menu.addAction(QStringLiteral("Dislike"), [applyPref] { applyPref(QStringLiteral("dislike")); });
                };
                bar->setPersonalControls(true, std::move(ui));
            });
            return;
        }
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
            m_presentedSnapshot.reset();
            bar->setPersonalControls(true);
            return;
        }
        m_presentedSnapshot = *result.value;
        const auto subject = QString::fromStdString(m_presentedSnapshot->view->subject);
        if (track.localFile)
            m_pending->fileSubjects.insert(track.localFile->id, subject);
        applyPresentedControls();
    });
}

void RatingSyncController::applyPresentedControls()
{
    if (!m_presentedSnapshot || !m_presentedSnapshot->view) return;
    auto *bar = m_window.m_playerBar;
    const auto &track = m_presentedTrack;
    const auto &snapshot = *m_presentedSnapshot;
    const auto &view = *snapshot.view;
    const auto subject = QString::fromStdString(view.subject);

    PendingValue effectiveRating = PendingState::valueFromView(view, EditKind::Rating);
    PendingState::applyCommittedOverlay(m_pending->recentCommitted, {subject, EditKind::Rating}, view.ratings, effectiveRating);
    if (const auto it = m_pending->edits.find({subject, EditKind::Rating}); it != m_pending->edits.end()) {
        effectiveRating = it->second.desired;
        effectiveRating.conflict = false;
    }
    PendingValue effectivePreference = PendingState::valueFromView(view, EditKind::Preference);
    PendingState::applyCommittedOverlay(m_pending->recentCommitted, {subject, EditKind::Preference}, view.preference.group, effectivePreference);
    if (const auto it = m_pending->edits.find({subject, EditKind::Preference}); it != m_pending->edits.end()) {
        effectivePreference = it->second.desired;
        effectivePreference.conflict = false;
    }

    const bool ratingConflict = effectiveRating.conflict;
    const bool preferenceConflict = effectivePreference.conflict;
    const bool liked = effectivePreference.state == PersonalState::Set && effectivePreference.preference == Preference::Like;
    const bool disliked = effectivePreference.state == PersonalState::Set && effectivePreference.preference == Preference::Dislike;
    const std::optional<unsigned> activeScore = effectiveRating.state == PersonalState::Set && effectiveRating.rating >= 0
        ? std::optional<unsigned>(static_cast<unsigned>(effectiveRating.rating)) : std::nullopt;

    PlayerBar::PersonalControls ui{};
    ui.rating = activeScore ? static_cast<int>(*activeScore)
        : effectiveRating.state == PersonalState::Unobserved ? track.rating0To100 : Rating::unset;
    ui.ratingDescription = ratingDescriptionText(effectiveRating.state, activeScore, ratingConflict, track);
    ui.preferenceDescription = preferenceDescriptionText(effectivePreference.state, effectivePreference.preference, preferenceConflict);
    ui.detailsAction = ratingConflict ? QStringLiteral("Rating conflict")
        : preferenceConflict ? QStringLiteral("Preference conflict")
        : effectiveRating.state == PersonalState::Withheld || effectivePreference.state == PersonalState::Withheld
            ? QStringLiteral("Withheld") : QStringLiteral("Details");
    if (!ratingConflict) {
        ui.rate = [this, track, snapshot](int value) {
            save(track, snapshot, {}, value, QStringLiteral("player_bar"), true);
        };
    }
    if (!preferenceConflict) {
        ui.heartAction = liked ? QStringLiteral("Clear like") : QStringLiteral("Like");
        ui.heart = [this, track, snapshot, liked] {
            save(track, snapshot, liked ? QStringLiteral("clear") : QStringLiteral("like"), -1, {}, true);
        };
        if (disliked) ui.clearDislike = [this, track, snapshot] {
            save(track, snapshot, QStringLiteral("clear"), -1, {}, true);
        };
        ui.preferenceMenu = [this, track, snapshot, effectivePreference](QMenu &menu) {
            menu.addSection(preferenceDescriptionText(effectivePreference.state, effectivePreference.preference, false));
            appendPreferenceActions(menu, track, snapshot, true);
        };
    }
    ui.inspect = [this, track, snapshot] { inspect(track, snapshot); };
    bar->setPersonalControls(true, std::move(ui));
    if (track.hasServiceSource() && !ratingConflict && activeScore && m_window.m_player) {
        const Track live = m_window.m_player->currentTrack();
        const int confirmed = static_cast<int>(*activeScore);
        const QString recSubject = QString::fromStdString(view.subject);
        const bool sameOccurrence = (!track.queueOccurrenceId.isEmpty() && live.queueOccurrenceId == track.queueOccurrenceId)
            || (!recSubject.isEmpty() && live.localCatalogue
                && (live.localCatalogue->recording == recSubject
                    || live.localCatalogue->canonicalRecording == recSubject
                    || live.localCatalogue->observedRecording == recSubject));
        if (sameOccurrence && live.path == track.path && live.effectiveRating0To100 != confirmed) {
            const auto routing = m_window.m_core ? m_window.m_core->serviceRouting() : nullptr;
            const auto ownerKey = extensionTrackOwnerKey(track, routing.get());
            m_window.m_player->updateTrackRating(track.path, confirmed, true, recSubject, ownerKey);
        }
    }
}

void RatingSyncController::appendPreferenceActions(QMenu &menu, const Track &track, const Snapshot &snapshot, bool player)
{
    const auto &view = *snapshot.view;
    const auto subject = QString::fromStdString(view.subject);
    PendingValue effective = PendingState::valueFromView(view, EditKind::Preference);
    PendingState::applyCommittedOverlay(m_pending->recentCommitted, {subject, EditKind::Preference}, view.preference.group, effective);
    if (const auto it = m_pending->edits.find({subject, EditKind::Preference}); it != m_pending->edits.end()) {
        effective = it->second.desired;
        effective.conflict = false;
    }
    if (effective.conflict) return;
    const auto add = [&](const QString &label, const QString &value) {
        menu.addAction(label, this, [this, track, snapshot, value, player] {
            save(track, snapshot, value, -1, {}, player);
        });
    };
    const auto prefValue = effective.state == PersonalState::Set ? effective.preference : std::nullopt;
    if (prefValue != Preference::Like) add(QStringLiteral("♡  Like"), QStringLiteral("like"));
    if (prefValue != Preference::Dislike) add(QStringLiteral("Dislike"), QStringLiteral("dislike"));
    if (prefValue) {
        add(*prefValue == Preference::Like ? QStringLiteral("Clear like") : QStringLiteral("Clear dislike"),
            QStringLiteral("clear"));
    }
}

void RatingSyncController::appendTrackPersonalMenu(QMenu &menu, const Track &track)
{
    if (!m_window.m_core->environment().selectedHistory
        || (recordingOf(track).isEmpty() && !track.localFile && !track.hasServiceSource())) return;
    auto *personal = menu.addMenu(QStringLiteral("Rating && preference"));
    personal->addAction(QStringLiteral("Loading Core annotations…"))->setEnabled(false);
    m_window.m_libraryReader->personalAnnotations(personal, 1, recordingOf(track), track, [this, personal, track](auto result) {
        personal->clear();
        if (!result.ok()) {
            if (track.hasServiceSource()) {
                auto applyPref = [this, track](const QString &pref) {
                    m_window.m_core->admitExtensionTracks(this, {track},
                        [this, receiver = QPointer(this), pref](AppCore::LocalFileAdmissionResult admitted) {
                            if (!receiver || admitted.items.isEmpty() || !admitted.items.front().track) return;
                            const Track t = *admitted.items.front().track;
                            const QString rec = recordingOf(t);
                            if (rec.isEmpty()) return;
                            enqueueEdit(t, rec, /*isPreference=*/true, /*isRelease=*/false, pref, -1,
                                QStringLiteral("track_menu"), {}, true);
                        });
                };
                personal->addAction(QStringLiteral("Like"), this, [applyPref] { applyPref(QStringLiteral("like")); });
                personal->addAction(QStringLiteral("Dislike"), this, [applyPref] { applyPref(QStringLiteral("dislike")); });
                return;
            }
            personal->addAction(QStringLiteral("Core annotations unavailable"))->setEnabled(false);
            return;
        }
        const auto &snapshot = *result.value;
        const auto &view = *snapshot.view;
        const auto subject = QString::fromStdString(view.subject);
        if (track.localFile) m_pending->fileSubjects.insert(track.localFile->id, subject);
        PendingValue effectivePref = PendingState::valueFromView(view, EditKind::Preference);
        PendingState::applyCommittedOverlay(m_pending->recentCommitted, {subject, EditKind::Preference}, view.preference.group, effectivePref);
        if (const auto it = m_pending->edits.find({subject, EditKind::Preference}); it != m_pending->edits.end()) {
            effectivePref = it->second.desired;
            effectivePref.conflict = false;
        }
        PendingValue effectiveRating = PendingState::valueFromView(view, EditKind::Rating);
        PendingState::applyCommittedOverlay(m_pending->recentCommitted, {subject, EditKind::Rating}, view.ratings, effectiveRating);
        if (const auto it = m_pending->edits.find({subject, EditKind::Rating}); it != m_pending->edits.end()) {
            effectiveRating = it->second.desired;
            effectiveRating.conflict = false;
        }
        personal->addSection(preferenceDescriptionText(effectivePref.state, effectivePref.preference, effectivePref.conflict));
        appendPreferenceActions(*personal, track, snapshot, false);
        const auto details = effectiveRating.conflict ? QStringLiteral("Rating conflict…")
            : effectivePref.conflict ? QStringLiteral("Preference conflict…") : QStringLiteral("Rating and preference details…");
        personal->addAction(details, this, [this, track, snapshot] { inspect(track, snapshot); });
        if (effectiveRating.state == PersonalState::Set && effectiveRating.rating >= 0 && !effectiveRating.conflict)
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
    m_window.m_libraryReader->personalAnnotations(rating, 1, release, {}, [this, rating, display, release](auto result) {
        rating->clear();
        if (!result.ok()) {
            rating->addAction(QStringLiteral("Core rating unavailable"))->setEnabled(false);
            return;
        }
        const auto &snapshot = *result.value;
        PendingValue effective = PendingState::valueFromView(*snapshot.view, EditKind::Rating);
        PendingState::applyCommittedOverlay(m_pending->recentCommitted, {release, EditKind::Rating}, snapshot.view->ratings, effective);
        if (const auto it = m_pending->edits.find({release, EditKind::Rating}); it != m_pending->edits.end()) {
            effective = it->second.desired;
            effective.conflict = false;
        }
        const std::optional<unsigned> activeScore = effective.state == PersonalState::Set && effective.rating >= 0
            ? std::optional<unsigned>(static_cast<unsigned>(effective.rating)) : std::nullopt;
        rating->addSection(ratingDescriptionText(effective.state, activeScore, effective.conflict, display));
        rating->addAction(effective.conflict ? QStringLiteral("Rating conflict…") : QStringLiteral("Rating details…"),
            this, [this, display, snapshot] { inspect(display, snapshot); });
        if (!effective.conflict) {
            for (int value = 10; value <= 100; value += 10) {
                rating->addAction(StarRating::exactText(value), this, [this, display, snapshot, value] {
                    save(display, snapshot, {}, value);
                });
            }
            if (activeScore) rating->addAction(QStringLiteral("Clear rating"), this, [this, display, snapshot] {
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
    const QString &source, bool)
{
    const auto subject = QString::fromStdString(snapshot.view->subject);
    const bool isPreference = !preference.isEmpty();
    const bool isRelease = subject.startsWith(QLatin1String("release_"));
    const bool conflictResolution = source == QLatin1String("conflict_resolution");
    enqueueEdit(std::move(track), subject, isPreference, isRelease, preference, rating, source, snapshot, conflictResolution);
}

void RatingSyncController::applyViews(const Track &target, const EditKey &key, const PendingValue &value,
    bool releaseFlag, bool persistSearchCache)
{
    if (key.kind == EditKind::Rating) {
        const auto [displayed, hasUser] = PendingState::displayRatingFor(value, target.rating0To100);
        if (releaseFlag) {
            int fallback = Rating::unset;
            for (const Album &album : m_window.m_visibleAlbums) {
                if (album.browseId == key.subject || album.selectionKey() == key.subject) {
                    fallback = album.averageRating0To100;
                    break;
                }
            }
            const auto [albumDisplayed, _] = PendingState::displayRatingFor(value, fallback);
            const bool albumHasUser = value.state == PersonalState::Set;
            for (Album &album : m_window.m_visibleAlbums) {
                if (album.browseId == key.subject || album.selectionKey() == key.subject) {
                    album.effectiveRating0To100 = albumDisplayed;
                    album.hasUserRating = albumHasUser;
                }
            }
            m_window.m_albumGrid->updateReleaseRating(key.subject, albumDisplayed, albumHasUser);
            if (m_window.m_musicExplorerView)
                m_window.m_musicExplorerView->updateReleaseRating(key.subject, albumDisplayed, albumHasUser);
        } else {
            const bool coreMode = bool(m_window.m_core->environment().selectedHistory);
            const QString &path = target.path;
            const QString recSubject = key.subject.startsWith(QLatin1String("file:")) ? QString() : key.subject;
            m_window.m_trackTable->updateTrackRating(path, displayed, hasUser, recSubject);
            m_window.m_queueStore->updateTrackRating(path, displayed, hasUser, /*useFileFallback=*/!coreMode, recSubject);
            const bool revertToFileTag = value.state == PersonalState::Unobserved;
            if (m_window.m_playlistView)
                m_window.m_playlistView->updateTrackRating(path, displayed, recSubject, revertToFileTag);
            if (m_window.m_musicExplorerView)
                m_window.m_musicExplorerView->updateTrackRating(path, displayed, hasUser, recSubject);
            if (m_window.m_libraryFileExplorer)
                m_window.m_libraryFileExplorer->updateTrackRating(path, displayed, hasUser, /*useFileFallback=*/!coreMode);
            if (m_window.m_freeRoamFileExplorer)
                m_window.m_freeRoamFileExplorer->updateTrackRating(path, displayed, hasUser, /*useFileFallback=*/!coreMode);
            if (m_window.m_searchView)
                m_window.m_searchView->updateTrackRating(path, displayed, recSubject, persistSearchCache);
            if (m_window.m_catalogueView) {
                const auto routing = m_window.m_core ? m_window.m_core->serviceRouting() : nullptr;
                const QString ownerKey = target.hasServiceSource()
                    ? trackFlagCacheKey(target, routing.get())
                    : QString{};
                m_window.m_catalogueView->updateTrackRating(path, recSubject, displayed, hasUser, ownerKey);
            }
        }
    }
    if (m_presentedSnapshot && m_presentedSnapshot->view
        && QString::fromStdString(m_presentedSnapshot->view->subject) == key.subject) {
        applyPresentedControls();
    }
}

void RatingSyncController::cleanupAndErase(const EditKey &key)
{
    auto it = m_pending->edits.find(key);
    if (it == m_pending->edits.end()) return;
    if (it->second.inFlight && m_pending->inFlightCount > 0) --m_pending->inFlightCount;
    it->second.queued = false;
    if (it->second.debounceTimer) {
        it->second.debounceTimer->stop();
        it->second.debounceTimer->deleteLater();
    }
    if (it->second.initRequest) {
        it->second.initRequest->deleteLater();
    }
    m_pending->edits.erase(it);
}

void RatingSyncController::enqueueReady(const EditKey &key)
{
    auto it = m_pending->edits.find(key);
    if (it == m_pending->edits.end()) return;
    auto &entry = it->second;
    if (entry.inFlight || !entry.initialized || entry.queued) return;
    if (entry.debounceTimer) entry.debounceTimer->stop();
    if (!entry.forceCommit && PendingState::valuesEquivalent(key.kind, entry.confirmed, entry.desired, entry.track.rating0To100)) {
        const EditKey keyCopy = key;
        const Track target = entry.track;
        const PendingValue restored = entry.confirmed;
        const bool releaseFlag = entry.isRelease;
        cleanupAndErase(keyCopy);
        applyViews(target, keyCopy, restored, releaseFlag);
        if (keyCopy.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
            m_window.refreshAlbumGrid(false);
        return;
    }
    entry.queued = true;
    m_pending->readyQueue.push_back(key);
}

void RatingSyncController::pumpReadyQueue()
{
    while (m_pending->inFlightCount < PendingState::kMaxInFlightCommits && !m_pending->readyQueue.empty()) {
        const EditKey key = m_pending->readyQueue.front();
        m_pending->readyQueue.pop_front();
        auto it = m_pending->edits.find(key);
        if (it == m_pending->edits.end()) continue;
        auto &entry = it->second;
        if (!entry.queued || entry.inFlight || !entry.initialized || !entry.timerElapsed) continue;
        entry.queued = false;
        if (!entry.forceCommit
            && PendingState::valuesEquivalent(key.kind, entry.confirmed, entry.desired, entry.track.rating0To100)) {
            const Track target = entry.track;
            const PendingValue restored = entry.confirmed;
            const bool releaseFlag = entry.isRelease;
            cleanupAndErase(key);
            applyViews(target, key, restored, releaseFlag);
            if (key.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
                m_window.refreshAlbumGrid(false);
            continue;
        }
        dispatchEdit(key, /*immediateRead=*/false);
    }
}

void RatingSyncController::dispatchEdit(const EditKey &key, bool immediateRead)
{
    auto it = m_pending->edits.find(key);
    if (it == m_pending->edits.end()) return;
    auto &entry = it->second;
    if (entry.inFlight || !entry.initialized) return;
    if (entry.debounceTimer) entry.debounceTimer->stop();
    static std::atomic<quint64> s_nextEditToken{1};
    const quint64 editToken = s_nextEditToken.fetch_add(1, std::memory_order_relaxed);
    entry.queued = false;
    entry.inFlight = true;
    entry.inFlightToken = editToken;
    ++m_pending->inFlightCount;
    entry.inFlightValue = entry.desired;
    const quint64 generation = entry.generation;
    const Track commitTrack = entry.track;
    const QString commitSource = entry.source;
    const auto expectedHeads = entry.expectedHeads;
    const PendingValue committedValue = entry.inFlightValue;
    const bool isPref = key.kind == EditKind::Preference;
    const QString prefText = isPref ? PendingState::preferenceString(committedValue) : QString();
    const int commitRating = isPref ? -1
        : (committedValue.state == PersonalState::Set ? committedValue.rating : Rating::unset);

    auto onReply = [this, key, generation, editToken, committedValue, expectedHeads,
        receiver = QPointer(this)](std::vector<std::string> revisions, QString error) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [this, key, generation, editToken, committedValue, expectedHeads,
            revisions = std::move(revisions), error = std::move(error)]() mutable {
            auto replyIt = m_pending->edits.find(key);
            if (replyIt == m_pending->edits.end() || replyIt->second.generation != generation) return;
            auto &active = replyIt->second;
            if (active.inFlight) {
                active.inFlight = false;
                active.inFlightToken = 0;
                if (m_pending->inFlightCount > 0) --m_pending->inFlightCount;
            }
            if (!error.isEmpty()) {
                const Track target = active.track;
                const PendingValue confirmed = active.confirmed;
                const bool releaseFlag = active.isRelease;
                cleanupAndErase(key);
                applyViews(target, key, confirmed, releaseFlag);
                if (key.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
                    m_window.refreshAlbumGrid(false);
                m_window.statusBar()->showMessage(
                    QStringLiteral("Personal edit could not be saved. %1").arg(userFacingError(error)), 10000);
                m_window.m_core->post([editToken](AppCore &core) {
                    core.ratingSyncService()->acknowledgeEditFailure(editToken);
                });
                presentTrackInternal(m_window.m_player->currentTrack(), true);
                pumpReadyQueue();
                return;
            }
            active.confirmed = committedValue;
            active.confirmed.conflict = false;
            active.forceCommit = false;
            std::ranges::sort(revisions);
            active.expectedHeads = revisions;
            PendingState::recordCommittedOverlay(m_pending->recentCommitted, key, active.confirmed, expectedHeads, revisions);

            if (!PendingState::valuesEquivalent(key.kind, active.confirmed, active.desired, active.track.rating0To100)) {
                active.timerElapsed = true;
                enqueueReady(key);
                pumpReadyQueue();
                return;
            }

            const Track target = active.track;
            const PendingValue finalValue = active.confirmed;
            const bool releaseFlag = active.isRelease;
            cleanupAndErase(key);
            applyViews(target, key, finalValue, releaseFlag, /*persistSearchCache=*/true);
            if (m_presentedSnapshot && m_presentedSnapshot->view
                && QString::fromStdString(m_presentedSnapshot->view->subject) == key.subject) {
                presentTrackInternal(m_window.m_player->currentTrack(), true);
            }
            pumpReadyQueue();
        }, Qt::QueuedConnection);
    };

    m_window.m_core->post([commitTrack, subject = key.subject, isPref, prefText, commitRating, commitSource,
        expectedHeads, immediateRead, editToken, onReply = std::move(onReply)](AppCore &core) mutable {
        if (!isPref && commitTrack.localFile && !commitTrack.localFile->adHoc) {
            core.ratingSyncService()->applyIsolatedRating(commitTrack, commitRating,
                [onReply = std::move(onReply)](RatingEditAck result) mutable {
                    onReply(std::move(result.revisions), std::move(result.error));
                }, commitSource, {}, expectedHeads, subject, immediateRead, editToken);
        } else {
            const auto ownerKey = commitTrack.hasServiceSource()
                ? extensionTrackOwnerKey(commitTrack, core.serviceRouting().get())
                : std::nullopt;
            core.ratingSyncService()->editPersonalAnnotation(subject, prefText, commitRating, expectedHeads,
                [corePtr = QPointer<AppCore>(&core), commitTrack, subject, isPref, prefText, onReply = std::move(onReply)]
                (QString, std::vector<std::string> revisions, QString error) mutable {
                    if (isPref && error.isEmpty() && corePtr) {
                        corePtr->propagatePreferenceToExtension(commitTrack, subject, prefText, /*playbackCheckOnly=*/false);
                    }
                    onReply(std::move(revisions), std::move(error));
                }, editToken, ownerKey);
        }
    });
}

void RatingSyncController::enqueueEdit(Track track, const QString &rawSubject, bool isPreference, bool isRelease,
    const QString &preference, int rating, const QString &source, std::optional<Snapshot> snapshot, bool forceImmediate)
{
    const EditKind kind = isPreference ? EditKind::Preference : EditKind::Rating;
    QString subject = rawSubject;
    if (subject.isEmpty() && snapshot && snapshot->view)
        subject = QString::fromStdString(snapshot->view->subject);
    if (subject.isEmpty() && track.localFile) {
        if (const auto known = m_pending->fileSubjects.value(track.localFile->id); !known.isEmpty())
            subject = known;
        else
            subject = QStringLiteral("file:") + track.localFile->id;
    }
    if (subject.isEmpty()) return;

    if (!snapshot && m_presentedSnapshot && m_presentedSnapshot->view
        && QString::fromStdString(m_presentedSnapshot->view->subject) == subject) {
        snapshot = m_presentedSnapshot;
    }

    const EditKey key{subject, kind};
    auto it = m_pending->edits.find(key);
    const bool isNew = it == m_pending->edits.end();
    auto &entry = m_pending->edits[key];
    if (isNew) {
        entry.key = key;
        entry.isRelease = isRelease;
        entry.generation = m_pending->nextGeneration++;
        if (kind == EditKind::Rating) {
            if (isRelease) {
                entry.confirmed = {PersonalState::Unobserved, Rating::unset, std::nullopt, false};
                for (const Album &album : m_window.m_visibleAlbums) {
                    if (album.browseId == subject || album.selectionKey() == subject) {
                        if (album.hasUserRating && album.effectiveRating0To100 >= 0)
                            entry.confirmed = {PersonalState::Set, album.effectiveRating0To100, std::nullopt, false};
                        break;
                    }
                }
            } else if (track.hasUserRating && track.effectiveRating0To100 >= 0) {
                entry.confirmed = {PersonalState::Set, track.effectiveRating0To100, std::nullopt, false};
            } else if (track.hasUserRating && track.effectiveRating0To100 < 0) {
                entry.confirmed = {PersonalState::Cleared, Rating::unset, std::nullopt, false};
            } else {
                entry.confirmed = {PersonalState::Unobserved, Rating::unset, std::nullopt, false};
            }
        }
    }

    if (track.localFile || !entry.track.localFile) entry.track = std::move(track);
    if (!source.isEmpty()) entry.source = source;
    entry.isRelease = entry.isRelease || isRelease;
    entry.desired = PendingState::valueFromInput(kind, preference, rating);
    if (forceImmediate) entry.forceCommit = true;

    if (snapshot && snapshot->view && (!entry.initialized || forceImmediate)) {
        const auto &view = *snapshot->view;
        const auto &group = kind == EditKind::Rating ? view.ratings : view.preference.group;
        entry.confirmed = PendingState::valueFromView(view, kind);
        entry.expectedHeads = PendingState::annotationHeadIds(group);
        if (!forceImmediate) {
            PendingState::applyCommittedOverlay(m_pending->recentCommitted, key, group, entry.confirmed, &entry.expectedHeads);
        }
        entry.lastSnapshotView = snapshot->view;
        entry.initialized = true;
        if (entry.initRequest) {
            entry.initRequest->deleteLater();
            entry.initRequest = nullptr;
        }
        if (entry.track.localFile)
            m_pending->fileSubjects.insert(entry.track.localFile->id, QString::fromStdString(view.subject));
    }

    // Check genuine pre-existing conflict before applying non-resolution edits.
    if (entry.initialized && entry.confirmed.conflict && !entry.forceCommit && !entry.inFlight) {
        const Track target = entry.track;
        const auto view = entry.lastSnapshotView;
        cleanupAndErase(key);
        if (view) inspect(target, Snapshot{view});
        return;
    }

    applyViews(entry.track, key, entry.desired, entry.isRelease);

    if (entry.inFlight) return;

    if (entry.initialized && !entry.forceCommit
        && PendingState::valuesEquivalent(key.kind, entry.confirmed, entry.desired, entry.track.rating0To100)) {
        const Track target = entry.track;
        const PendingValue restored = entry.confirmed;
        const bool releaseFlag = entry.isRelease;
        cleanupAndErase(key);
        applyViews(target, key, restored, releaseFlag);
        if (key.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
            m_window.refreshAlbumGrid(false);
        return;
    }

    if (!entry.initialized && !entry.initRequest) {
        auto *req = new QObject(this);
        entry.initRequest = req;
        const quint64 generation = entry.generation;
        const QString querySubject = key.subject.startsWith(QLatin1String("file:")) ? QString() : key.subject;
        m_window.m_libraryReader->personalAnnotations(req, 1, querySubject, entry.track,
            [this, req, key, generation](auto result) {
                req->deleteLater();
                auto initIt = m_pending->edits.find(key);
                if (initIt == m_pending->edits.end() || initIt->second.generation != generation) return;
                initIt->second.initRequest = nullptr;
                if (!result.ok()) {
                    const Track target = initIt->second.track;
                    const PendingValue confirmed = initIt->second.confirmed;
                    const bool releaseFlag = initIt->second.isRelease;
                    cleanupAndErase(key);
                    applyViews(target, key, confirmed, releaseFlag);
                    if (key.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
                        m_window.refreshAlbumGrid(false);
                    m_window.statusBar()->showMessage(
                        QStringLiteral("Core rating unavailable. %1").arg(userFacingError(result.error.message)), 10000);
                    return;
                }
                const auto &loaded = *result.value;
                const auto &view = *loaded.view;
                const QString resolvedSubject = QString::fromStdString(view.subject);
                if (initIt->second.track.localFile)
                    m_pending->fileSubjects.insert(initIt->second.track.localFile->id, resolvedSubject);

                EditKey activeKey = key;
                if (resolvedSubject != key.subject) {
                    const EditKey canonicalKey{resolvedSubject, key.kind};
                    auto existing = m_pending->edits.find(canonicalKey);
                    if (existing != m_pending->edits.end()) {
                        existing->second.desired = initIt->second.desired;
                        if (initIt->second.track.localFile) existing->second.track = initIt->second.track;
                        if (!initIt->second.source.isEmpty()) existing->second.source = initIt->second.source;
                        existing->second.timerElapsed = existing->second.timerElapsed || initIt->second.timerElapsed;
                        existing->second.forceCommit = existing->second.forceCommit || initIt->second.forceCommit;
                        cleanupAndErase(key);
                        initIt = existing;
                    } else {
                        PendingState::PendingEdit moved = std::move(initIt->second);
                        moved.key = canonicalKey;
                        moved.queued = false;
                        m_pending->edits.erase(initIt);
                        initIt = m_pending->edits.emplace(canonicalKey, std::move(moved)).first;
                    }
                    activeKey = canonicalKey;
                }

                auto &active = initIt->second;
                if (!active.initialized) {
                    const auto &group = activeKey.kind == EditKind::Rating ? view.ratings : view.preference.group;
                    active.confirmed = PendingState::valueFromView(view, activeKey.kind);
                    active.expectedHeads = PendingState::annotationHeadIds(group);
                    if (!active.forceCommit) {
                        PendingState::applyCommittedOverlay(m_pending->recentCommitted, activeKey, group, active.confirmed, &active.expectedHeads);
                    }
                    active.lastSnapshotView = loaded.view;
                    active.initialized = true;
                }

                if (active.confirmed.conflict && !active.forceCommit && !active.inFlight) {
                    const Track target = active.track;
                    const PendingValue confirmed = active.confirmed;
                    const bool releaseFlag = active.isRelease;
                    cleanupAndErase(activeKey);
                    applyViews(target, activeKey, confirmed, releaseFlag);
                    if (activeKey.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
                        m_window.refreshAlbumGrid(false);
                    inspect(target, loaded);
                    return;
                }

                if (!active.inFlight && !active.forceCommit
                    && PendingState::valuesEquivalent(activeKey.kind, active.confirmed, active.desired, active.track.rating0To100)) {
                    const Track target = active.track;
                    const PendingValue confirmed = active.confirmed;
                    const bool releaseFlag = active.isRelease;
                    cleanupAndErase(activeKey);
                    applyViews(target, activeKey, confirmed, releaseFlag);
                    if (activeKey.kind == EditKind::Rating && releaseFlag && m_window.browsingLocalCatalogue())
                        m_window.refreshAlbumGrid(false);
                    return;
                }

                applyViews(active.track, activeKey, active.desired, active.isRelease);
                if (!active.inFlight && (active.timerElapsed || m_debounceMs == 0 || active.forceCommit)) {
                    active.timerElapsed = true;
                    enqueueReady(activeKey);
                    pumpReadyQueue();
                }
            });
    }

    if (forceImmediate || m_debounceMs == 0) {
        entry.timerElapsed = true;
        if (entry.initialized) {
            enqueueReady(key);
            pumpReadyQueue();
        }
        return;
    }

    if (!entry.debounceTimer) {
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        entry.debounceTimer = timer;
    }
    entry.timerElapsed = false;
    entry.queued = false;
    entry.debounceTimer->disconnect(this);
    const quint64 generation = entry.generation;
    connect(entry.debounceTimer, &QTimer::timeout, this, [this, generation] {
        for (auto &[editKey, pending] : m_pending->edits) {
            if (pending.generation != generation) continue;
            const EditKey matchedKey = editKey;
            pending.timerElapsed = true;
            if (pending.initialized && !pending.inFlight) {
                enqueueReady(matchedKey);
                pumpReadyQueue();
            }
            return;
        }
    });
    entry.debounceTimer->start(m_debounceMs);
}

void RatingSyncController::flushPendingEdits(bool forShutdown)
{
    if (!forShutdown) {
        std::vector<EditKey> keys;
        keys.reserve(m_pending->edits.size());
        for (const auto &[key, _] : m_pending->edits) keys.push_back(key);
        for (const auto &key : keys) {
            auto it = m_pending->edits.find(key);
            if (it == m_pending->edits.end()) continue;
            auto &entry = it->second;
            if (entry.debounceTimer) entry.debounceTimer->stop();
            entry.timerElapsed = true;
            if (!entry.inFlight && entry.initialized) enqueueReady(key);
        }
        pumpReadyQueue();
        return;
    }

    std::vector<EditKey> ordered;
    ordered.reserve(m_pending->edits.size());
    std::set<EditKey> seen;
    for (const auto &key : m_pending->readyQueue) {
        if (m_pending->edits.contains(key) && seen.insert(key).second) ordered.push_back(key);
    }
    for (const auto &[key, _] : m_pending->edits) {
        if (seen.insert(key).second) ordered.push_back(key);
    }

    const bool anyInFlight = m_pending->inFlightCount > 0;
    std::vector<RatingSyncService::PendingFlushEdit> immediateBatch;
    std::vector<RatingSyncService::PendingFlushEdit> followUpBatch;
    std::vector<quint64> inFlightTokens;
    std::vector<quint64> supersededTokens;
    for (const auto &key : ordered) {
        auto it = m_pending->edits.find(key);
        if (it == m_pending->edits.end()) continue;
        auto &entry = it->second;
        const bool isPref = key.kind == EditKind::Preference;
        const auto makeItem = [&](bool initialized, bool waitForIdle, bool hasExpectedHeads) {
            RatingSyncService::PendingFlushEdit item;
            item.track = entry.track;
            item.rawSubject = key.subject;
            if (entry.track.hasServiceSource()) {
                const auto routing = m_window.m_core ? m_window.m_core->serviceRouting() : nullptr;
                item.ownerKey = extensionTrackOwnerKey(entry.track, routing.get());
            }
            item.isPreference = isPref;
            item.isRelease = entry.isRelease;
            item.initialized = initialized;
            item.forceCommit = entry.forceCommit;
            item.waitForIdle = waitForIdle;
            item.hasExpectedHeads = hasExpectedHeads;
            if (hasExpectedHeads) item.expectedHeads = entry.expectedHeads;
            item.preference = isPref ? PendingState::preferenceString(entry.desired) : QString();
            item.rating = isPref ? -1
                : (entry.desired.state == PersonalState::Set ? entry.desired.rating : Rating::unset);
            item.source = entry.source;
            return item;
        };

        if (entry.inFlight) {
            if (!PendingState::valuesEquivalent(key.kind, entry.inFlightValue, entry.desired, entry.track.rating0To100)) {
                if (entry.inFlightToken != 0) supersededTokens.push_back(entry.inFlightToken);
                followUpBatch.push_back(makeItem(/*initialized=*/false, /*waitForIdle=*/true, /*hasExpectedHeads=*/false));
            } else if (entry.inFlightToken != 0) {
                inFlightTokens.push_back(entry.inFlightToken);
            }
        } else if (entry.initialized) {
            if (entry.forceCommit
                || !PendingState::valuesEquivalent(key.kind, entry.confirmed, entry.desired, entry.track.rating0To100)) {
                immediateBatch.push_back(makeItem(/*initialized=*/true, /*waitForIdle=*/false, /*hasExpectedHeads=*/true));
            }
        } else {
            const bool fileSubjectAlias = anyInFlight && key.subject.startsWith(QLatin1String("file:"));
            auto item = makeItem(/*initialized=*/false, /*waitForIdle=*/fileSubjectAlias, /*hasExpectedHeads=*/false);
            if (fileSubjectAlias) followUpBatch.push_back(std::move(item));
            else immediateBatch.push_back(std::move(item));
        }

        if (entry.debounceTimer) {
            entry.debounceTimer->stop();
            entry.debounceTimer->deleteLater();
        }
        if (entry.initRequest) entry.initRequest->deleteLater();
    }
    m_pending->edits.clear();
    m_pending->readyQueue.clear();
    m_pending->inFlightCount = 0;

    immediateBatch.reserve(immediateBatch.size() + followUpBatch.size());
    for (auto &item : followUpBatch) immediateBatch.push_back(std::move(item));
    if (!immediateBatch.empty() || !inFlightTokens.empty() || !supersededTokens.empty()) {
        m_window.m_core->post([batch = std::move(immediateBatch),
                               tokens = std::move(inFlightTokens),
                               superseded = std::move(supersededTokens)](AppCore &core) mutable {
            core.ratingSyncService()->flushEdits(std::move(batch), std::move(tokens), std::move(superseded));
        });
    }
}

void RatingSyncController::applyCoreRating(Track track, QString subject, int rating, const QString &source)
{
    const bool isRelease = subject.startsWith(QLatin1String("release_"));
    enqueueEdit(std::move(track), subject, /*isPreference=*/false, isRelease, {}, rating, source);
}

void RatingSyncController::applyReleaseRating(const QString &release, int rating)
{
    if (release.startsWith(QLatin1String("release_"))) applyCoreRating({}, release, rating, {});
    else m_window.statusBar()->showMessage(QStringLiteral("Select a Core release to rate it"), 5000);
}

void RatingSyncController::applyTrackRating(const Track &track, int rating, const QString &source)
{
    if (m_window.m_core->environment().selectedHistory) {
        if (track.localFile || !recordingOf(track).isEmpty())
            return applyCoreRating(track, recordingOf(track), rating, source);
        if (track.hasServiceSource()) {
            m_window.m_core->admitExtensionTracks(this, {track},
                [this, receiver = QPointer(this), rating, source](AppCore::LocalFileAdmissionResult result) {
                    if (!receiver) return;
                    if (!result.error.isEmpty() || result.items.isEmpty() || !result.items.front().track) {
                        const QString error = !result.error.isEmpty() ? result.error
                            : (!result.items.isEmpty() && !result.items.front().error.isEmpty()
                                ? result.items.front().error
                                : QStringLiteral("Could not admit extension track for Core rating"));
                        m_window.statusBar()->showMessage(error, 10000);
                        return;
                    }
                    const Track admitted = *result.items.front().track;
                    applyCoreRating(admitted, recordingOf(admitted), rating, source);
                });
            return;
        }
        if (!track.path.isEmpty() && !track.hasServiceSource() && !track.mpdCatalogue) {
            m_window.m_core->admitLocalFiles(this, {track.path},
                [this, receiver = QPointer(this), rating, source](AppCore::LocalFileAdmissionResult result) {
                    if (!receiver) return;
                    if (!result.error.isEmpty() || result.items.isEmpty() || !result.items.front().track) {
                        const QString error = !result.error.isEmpty() ? result.error
                            : (!result.items.isEmpty() && !result.items.front().error.isEmpty()
                                ? result.items.front().error
                                : QStringLiteral("Could not admit file for Core rating"));
                        m_window.statusBar()->showMessage(error, 10000);
                        return;
                    }
                    const Track admitted = *result.items.front().track;
                    applyCoreRating(admitted, recordingOf(admitted), rating, source);
                });
            return;
        }
    }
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
