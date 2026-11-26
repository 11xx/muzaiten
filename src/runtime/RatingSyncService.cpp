#include "runtime/RatingSyncService.h"
#include "runtime/CoreRatingWorker.h"
#include "db/Database.h"
#include "core/ScanReadWitness.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include <QDateTime>
#include <QFile>
#include "player/PlayerCore.h"
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <array>
#include <utility>

namespace {

constexpr std::size_t kMaxFlushInFlight = 4;
constexpr int kMaxFlushBusyRetries = 40;

std::vector<std::string> sortedHeadIds(const muzaiten::domain::AnnotationView &view)
{
    std::vector<std::string> ids;
    ids.reserve(view.heads.size());
    for (const auto &head : view.heads) ids.push_back(head.id);
    std::ranges::sort(ids);
    return ids;
}

bool flushEditEquivalent(const muzaiten::domain::PersonalView &view, const RatingSyncService::PendingFlushEdit &item)
{
    using muzaiten::domain::PersonalState;
    using muzaiten::domain::Preference;
    if (item.isPreference) {
        if (item.preference == QLatin1String("like"))
            return view.preference.state == PersonalState::Set && view.preference.value == Preference::Like;
        if (item.preference == QLatin1String("dislike"))
            return view.preference.state == PersonalState::Set && view.preference.value == Preference::Dislike;
        return view.preference.state == PersonalState::Cleared || view.preference.state == PersonalState::Unobserved;
    }
    if (item.rating >= 0) {
        return view.active.state == PersonalState::Set && view.active.score
            && static_cast<int>(*view.active.score) == item.rating;
    }
    return view.active.state == PersonalState::Cleared
        || (view.active.state == PersonalState::Unobserved && item.track.rating0To100 < 0);
}

} // namespace

RatingSyncService::RatingSyncService(StoreFile databasePath, Database &database, PlayerCore &player, QObject *parent, bool isolated)
    : QObject(parent), m_isolated(isolated), m_databasePath(std::move(databasePath)), m_database(database), m_player(player)
{
    m_coreReadPool.setMaxThreadCount(1);
}
RatingSyncService::~RatingSyncService()
{
    m_coreReadPool.waitForDone();
    Q_ASSERT(!running());
}
bool RatingSyncService::running() const
{
    return m_thread || m_activeCoreReads > 0 || m_activeCoreCommits > 0 || !m_flushQueue.empty()
        || m_flushRetryScheduled || (m_publication && m_publication->running());
}
void RatingSyncService::maybeEmitStopped()
{
    if (m_stopping && !m_stoppedEmitted && !running()) {
        m_stoppedEmitted = true;
        emit stopped();
    }
}
void RatingSyncService::setLocalSource(bool local) { m_local = local; }
void RatingSyncService::bindCoreOwner(muzaiten::domain::DomainCoordinator &owner)
{
    Q_ASSERT(m_isolated);
    m_coreOwner = &owner;
    m_publication = new CoreRatingWorker(owner, this);
    connect(m_publication, &CoreRatingWorker::notice, this, &RatingSyncService::notice);
    connect(m_publication, &CoreRatingWorker::changed, this, &RatingSyncService::queueChanged);
    connect(m_publication, &CoreRatingWorker::stopped, this, [this] {
        maybeEmitStopped();
    });
}

void RatingSyncService::startCoreRatingWorker()
{
    if (m_publication && !m_stopping) m_publication->wake();
}

void RatingSyncService::selectTrackForRating(QString path, std::function<void(Track, QString)> reply)
{
    using namespace muzaiten::domain;
    const auto nativePath = QFile::encodeName(path);
    if (!m_coreOwner || m_stopping || !m_local || QFile::decodeName(nativePath) != path) {
        reply({}, QStringLiteral("The local file cannot be selected"));
        return;
    }
    auto track = std::make_shared<Track>();
    track->path = std::move(path);
    auto read = m_coreOwner->readPair(this, [path = nativePath.toStdString(), track]
        (const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        auto selection = snapshot.core.ratingSelection(path);
        if (!selection) return std::unexpected(selection.error());
        if (*selection) {
            const auto &selected = **selection;
            auto capture = snapshot.core.currentFileCapture(selected.file);
            if (!capture) return std::unexpected(capture.error());
            const auto native = scanPathWitness(path);
            if (*capture && native && (*capture)->witness == native && (*capture)->version == selected.version) {
                const auto &current = **capture;
                const auto metadata = MetadataBlob::decodeChecked(QByteArray::fromRawData(
                    reinterpret_cast<const char *>(current.archive.data()), current.archive.size()), current.archiveSize, 256 * 1024);
                if (metadata) {
                    track->title = metadata->tags.value(QStringLiteral("TITLE")).value(0);
                    track->albumTitle = metadata->tags.value(QStringLiteral("ALBUM")).value(0);
                    track->localFile = LocalFileIdentity{QString::fromStdString(selected.file), selected.version, *native};
                    return {};
                }
            }
        }
        return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "The file needs a current accepted capture"});
    }, [track, reply](CoreResult<PairedCut> result) {
        if (!result) return reply({}, QString::fromStdString(result.error().detail));
        reply(std::move(*track), {});
    });
    if (!read) reply({}, QString::fromStdString(read.error().detail));
}

void RatingSyncService::applyIsolatedRating(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
    QString surface, std::function<bool()>, std::optional<std::vector<std::string>> expectedHeads,
    QString expectedSubject, bool immediateRead)
{
    applyIsolatedRatingInternal(track, rating, std::move(reply), std::move(surface), std::move(expectedHeads),
        std::move(expectedSubject), immediateRead, /*allowDuringShutdown=*/false);
}

void RatingSyncService::applyIsolatedRatingInternal(const Track &track, int rating, std::function<void(RatingEditAck)> reply,
    QString surface, std::optional<std::vector<std::string>> expectedHeads,
    QString expectedSubject, bool immediateRead, bool allowDuringShutdown, bool *busyOut)
{
    using namespace muzaiten::domain;
    if (busyOut) *busyOut = false;
    const auto reject = [reply](QString error) { reply({std::move(error), {}, {}, {}, -1, {}}); };
    if ((!allowDuringShutdown && m_stopping) || !m_coreOwner || rating < -1 || rating > 100) {
        reject(QStringLiteral("Core recording rating is unavailable"));
        return;
    }
    const auto nativePath = QFile::encodeName(track.path);
    if (!track.localFile || QFile::decodeName(nativePath) != track.path) {
        reject(QStringLiteral("Select the current file before editing its rating"));
        return;
    }
    const auto path = nativePath.toStdString();
    const auto corePath = m_coreOwner->ratingCorePath();
    const auto held = *track.localFile;
    const auto recording = !expectedSubject.isEmpty()
        ? expectedSubject.toStdString()
        : (track.localCatalogue ? track.localCatalogue->recording.toStdString() : std::string{});

    struct PreparedRating {
        std::optional<RatingSelection> selected;
        std::optional<unsigned> previous;
    };
    const auto readCore = [corePath, path, held, recording]() -> CoreResult<PreparedRating> {
        const auto core = CoreStore::open(corePath);
        if (!core) return std::unexpected(core.error());
        auto selection = core->ratingSelection(path);
        if (!selection) return std::unexpected(selection.error());
        PreparedRating prepared;
        if (*selection) {
            auto &current = **selection;
            const auto liveWitness = scanPathWitness(path);
            const bool witnessCurrent = [&] {
                if (!liveWitness) return false;
                if (current.version == held.placementVersion)
                    return *liveWitness == held.observed && (!current.selectedSource || *liveWitness == *current.selectedSource);
                if (current.version < held.placementVersion) return false;
                if (!current.selectedSource || *liveWitness != *current.selectedSource) return false;
                const auto published = core->isRatingPublicationSuccessor(current.file, held.observed, *liveWitness);
                return published && *published;
            }();
            if (current.file != held.id.toStdString() || !witnessCurrent)
                return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "The selected file changed before the rating edit"});
            if (!recording.empty()) {
                const auto group = core->canonical(AliasRelation::SameAs, recording);
                if (!group) return std::unexpected(group.error());
                if (!std::ranges::binary_search(group->members, current.recording))
                    return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "The selected recording binding changed"});
            }
            current.selectedSource = *liveWitness;
            const std::array subjects{current.recording};
            if (const auto views = core->personalViews(current.listener, subjects); views && !views->empty())
                prepared.previous = views->front().active.score;
            prepared.selected = std::move(current);
        }
        return prepared;
    };

    auto submitPrepared = std::make_shared<std::function<void(CoreResult<PreparedRating>, bool, bool *)>>();
    *submitPrepared = [this, submitPrepared, readCore, reply, reject, rating, track, recording,
        surface = std::move(surface), expectedHeads = std::move(expectedHeads)](
            CoreResult<PreparedRating> prepared, bool retried, bool *syncBusy) mutable {
        if (!prepared) {
            reject(QString::fromStdString(prepared.error().detail));
            return;
        }
        if (!prepared->selected || !m_coreOwner) {
            reject(QStringLiteral("The selected file has no current accepted Core recording"));
            return;
        }
        const auto selected = std::make_shared<RatingSelection>(std::move(*prepared->selected));
        const auto previous = prepared->previous;
        const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
        const auto at = QDateTime::currentMSecsSinceEpoch();
        const RatingEdit value{rating < 0 ? std::nullopt : std::optional(static_cast<unsigned>(rating))};
        const auto subject = recording.empty() ? std::nullopt : std::optional<std::string>(recording);
        ++m_activeCoreCommits;
        auto sent = m_coreOwner->submit(this, {id, EditLocalRating{*selected, at, value, expectedHeads, subject}, {}},
            [this, submitPrepared, readCore, reply, reject, selected, previous, id, track, surface, rating, retried]
                (CoreResult<CoreCommandOutcome> saved) {
                Q_ASSERT(m_activeCoreCommits > 0);
                --m_activeCoreCommits;
                if (!saved) {
                    // Retry once if a concurrent rating tag publication advanced the
                    // placement version between the Core-only pre-read and commit.
                    if (!retried && m_coreOwner
                        && saved.error().code == CoreErrorCode::StaleRevision
                        && saved.error().detail != "Personal annotations changed before the edit"
                        && saved.error().detail != "The selected recording binding changed") {
                        auto refreshed = readCore();
                        if (refreshed && refreshed->selected && refreshed->selected->version > selected->version) {
                            (*submitPrepared)(std::move(refreshed), true, nullptr);
                            return;
                        }
                    }
                    reject(QString::fromStdString(saved.error().detail));
                    pumpFlushQueue();
                    maybeEmitStopped();
                    return;
                }
                if (!saved->replayed && !saved->revisions.empty()) {
                    const int explicitScore = previous ? static_cast<int>(*previous) : Rating::unset;
                    const int effectiveScore = previous ? explicitScore : track.effectiveRating0To100;
                    emit ratingEvent({track, previous.has_value(), explicitScore, effectiveScore,
                        rating, surface, QString::fromStdString(saved->revisions.front())});
                }
                const auto &displayPath = track.path;
                if (scanPathWitness(QFile::encodeName(displayPath).toStdString()) == selected->selectedSource) {
                    m_player.updateTrackRating(displayPath, rating, rating >= 0, /*useFileFallback=*/false);
                    emit ratingChanged(displayPath, rating, rating >= 0);
                }
                emit queueChanged();
                startCoreRatingWorker();
                reply({{}, QString::fromStdString(id), QString::fromStdString(selected->file),
                    QString::fromStdString(selected->recording), rating, std::move(saved->revisions)});
                pumpFlushQueue();
                maybeEmitStopped();
            });
        if (!sent) {
            Q_ASSERT(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            if (syncBusy && sent.error().code == CoreErrorCode::Busy) *syncBusy = true;
            reject(QString::fromStdString(sent.error().detail));
        }
    };

    if (immediateRead) {
        (*submitPrepared)(readCore(), false, busyOut);
        if (!busyOut) maybeEmitStopped();
        return;
    }
    ++m_activeCoreReads;
    m_coreReadPool.start([this, guard = QPointer(this), readCore, submitPrepared]() mutable {
        auto prepared = readCore();
        if (!guard) return;
        QMetaObject::invokeMethod(guard, [this, guard, prepared = std::move(prepared), submitPrepared]() mutable {
            if (!guard) return;
            Q_ASSERT(m_activeCoreReads > 0);
            --m_activeCoreReads;
            (*submitPrepared)(std::move(prepared), false, nullptr);
            pumpFlushQueue();
            maybeEmitStopped();
        }, Qt::QueuedConnection);
    });
}

void RatingSyncService::editPersonalAnnotation(QString subject, const QString &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads, std::function<void(QString, QString)> reply)
{
    editPersonalAnnotation(std::move(subject), preference, rating, std::move(expectedHeads),
        [reply = std::move(reply)](QString id, std::vector<std::string>, QString error) {
            reply(std::move(id), std::move(error));
        });
}

void RatingSyncService::editPersonalAnnotation(QString subject, const QString &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads,
    std::function<void(QString, std::vector<std::string>, QString)> reply)
{
    editPersonalAnnotationInternal(std::move(subject), preference, rating, std::move(expectedHeads),
        std::move(reply), /*allowDuringShutdown=*/false);
}

void RatingSyncService::editPersonalAnnotationInternal(QString subject, const QString &preference, int rating,
    std::optional<std::vector<std::string>> expectedHeads,
    std::function<void(QString, std::vector<std::string>, QString)> reply,
    bool allowDuringShutdown, bool *busyOut)
{
    using namespace muzaiten::domain;
    if (busyOut) *busyOut = false;
    const auto reject = [reply](const QString &why) { reply({}, {}, why); };
    if (!m_coreOwner || (!allowDuringShutdown && m_stopping))
        return reject(QStringLiteral("Core annotations are unavailable"));
    if (subject.isEmpty()) return reject(QStringLiteral("Select an accepted Core subject"));
    const auto core = CoreStore::open(m_coreOwner->ratingCorePath());
    if (!core) return reject(QStringLiteral("Core recordings are unavailable"));
    const auto installation = core->installation();
    const auto held = core->find(subject.toStdString());
    const bool isRating = preference.isEmpty();
    if (!installation || !held || !*held
        || ((*held)->kind != "recording" && !(isRating && (*held)->kind == "release")))
        return reject(QStringLiteral("Unknown Core annotation subject"));
    if (isRating ? (rating < -1 || rating > 100)
                 : (preference != QLatin1String("like") && preference != QLatin1String("dislike")
                     && preference != QLatin1String("clear")))
        return reject(QStringLiteral("Invalid personal annotation"));
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    const auto at = QDateTime::currentMSecsSinceEpoch();
    EditAnnotation edit{installation->listener, subject.toStdString(), at, RatingEdit{
        rating < 0 ? std::nullopt : std::optional(static_cast<unsigned>(rating))}, std::move(expectedHeads)};
    if (!isRating) {
        PreferenceEdit value;
        if (preference == QLatin1String("like")) value.preference = Preference::Like;
        if (preference == QLatin1String("dislike")) value.preference = Preference::Dislike;
        edit.value = value;
    }
    ++m_activeCoreCommits;
    const auto result = m_coreOwner->submit(this, CoreCommand{id, std::move(edit), {}},
        [this, reply, reject, id](CoreResult<CoreCommandOutcome> saved) {
            Q_ASSERT(m_activeCoreCommits > 0);
            --m_activeCoreCommits;
            if (!saved) {
                reject(QString::fromStdString(saved.error().detail));
            } else {
                reply(QString::fromStdString(id), std::move(saved->revisions), {});
            }
            pumpFlushQueue();
            maybeEmitStopped();
        });
    if (!result) {
        Q_ASSERT(m_activeCoreCommits > 0);
        --m_activeCoreCommits;
        if (busyOut && result.error().code == CoreErrorCode::Busy) *busyOut = true;
        reject(QString::fromStdString(result.error().detail));
        if (!busyOut) maybeEmitStopped();
    }
}

void RatingSyncService::flushEdits(std::vector<PendingFlushEdit> edits)
{
    if (m_stopping || edits.empty()) return;
    for (auto &edit : edits) m_flushQueue.push_back(std::move(edit));
    pumpFlushQueue();
}

void RatingSyncService::pumpFlushQueue()
{
    using namespace muzaiten::domain;
    if (m_flushRetryScheduled) return;
    while (!m_flushQueue.empty()) {
        if (!m_coreOwner) {
            m_flushQueue.clear();
            break;
        }
        const std::size_t inFlight = m_activeCoreCommits + static_cast<std::size_t>(std::max(0, m_activeCoreReads));
        if (inFlight >= kMaxFlushInFlight) break;
        if (m_flushQueue.front().waitForIdle && inFlight > 0) break;

        PendingFlushEdit item = std::move(m_flushQueue.front());
        m_flushQueue.pop_front();

        if (!item.initialized) {
            const auto store = CoreStore::open(m_coreOwner->ratingCorePath());
            if (!store) continue;
            const auto install = store->installation();
            if (!install) continue;
            std::string subject = item.rawSubject.startsWith(QLatin1String("file:"))
                ? std::string{} : item.rawSubject.toStdString();
            if (subject.empty() && item.track.localFile) {
                const auto native = QFile::encodeName(item.track.path).toStdString();
                const auto sel = store->ratingSelection(native);
                if (!sel || !*sel) continue;
                subject = (*sel)->recording;
            }
            if (subject.empty()) continue;
            const std::array subjects{subject};
            const auto views = store->personalViews(install->listener, subjects);
            if (!views || views->empty()) continue;
            const auto &view = views->front();
            const auto &group = item.isPreference ? view.preference.group : view.ratings;
            if (group.conflict() && !item.forceCommit) continue;
            if (!item.forceCommit && flushEditEquivalent(view, item)) continue;
            item.rawSubject = QString::fromStdString(subject);
            item.expectedHeads = sortedHeadIds(group);
            item.hasExpectedHeads = true;
            item.initialized = true;
        }

        const auto expected = item.hasExpectedHeads
            ? std::optional<std::vector<std::string>>(item.expectedHeads) : std::nullopt;
        bool busy = false;
        if (!item.isPreference && item.track.localFile) {
            applyIsolatedRatingInternal(item.track, item.rating, [](RatingEditAck) {},
                item.source, expected, item.rawSubject, /*immediateRead=*/true,
                /*allowDuringShutdown=*/true, &busy);
        } else if (!item.rawSubject.startsWith(QLatin1String("file:"))) {
            const QString prefText = item.isPreference ? item.preference : QString();
            const int score = item.isPreference ? -1 : item.rating;
            editPersonalAnnotationInternal(item.rawSubject, prefText, score, expected,
                [](QString, std::vector<std::string>, QString) {},
                /*allowDuringShutdown=*/true, &busy);
        }
        if (busy && item.busyRetries < kMaxFlushBusyRetries) {
            ++item.busyRetries;
            m_flushQueue.push_front(std::move(item));
            m_flushRetryScheduled = true;
            QTimer::singleShot(10, this, [this] {
                m_flushRetryScheduled = false;
                pumpFlushQueue();
            });
            return;
        }
    }
    maybeEmitStopped();
}

void RatingSyncService::review(std::optional<std::int64_t> before, ReviewReply reply)
{
    using namespace muzaiten::domain;
    if (!m_coreOwner || m_stopping) {
        reply({}, QStringLiteral("Core recording ratings are unavailable"));
        return;
    }
    auto rows = std::make_shared<std::vector<RatingReviewRow>>();
    auto read = m_coreOwner->readPair(this, [before, rows](const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        auto page = snapshot.core.ratingReview(before);
        if (!page) return std::unexpected(page.error());
        *rows = std::move(*page);
        return {};
    }, [rows, reply](CoreResult<PairedCut> result) {
        if (result) reply(std::move(*rows), {});
        else reply({}, QString::fromStdString(result.error().detail));
    });
    if (!read) reply({}, QString::fromStdString(read.error().detail));
}

void RatingSyncService::reviewRecording(Track track, std::string recording, std::optional<std::string> split,
    RecordingReviewReply reply)
{
    using namespace muzaiten::domain;
    if (!m_coreOwner || m_stopping || !m_local) {
        reply({}, {}, {}, QStringLiteral("Core recording ratings are unavailable"));
        return;
    }
    struct Review {
        std::string recording;
        std::vector<RatingReviewRow> rows;
        std::vector<RatingSplitChoice> splits;
    };
    auto page = std::make_shared<Review>();
    page->recording = std::move(recording);
    auto read = m_coreOwner->readPair(this, [page, track = std::move(track), split]
        (const PairedRead &snapshot, const auto &) -> CoreResult<void> {
        if (page->recording.empty()) {
            const auto path = QFile::encodeName(track.path);
            if (path.isEmpty() || QFile::decodeName(path) != track.path)
                return std::unexpected(CoreError{CoreErrorCode::UnsafePath, "Choose a current local recording"});
            const auto selected = snapshot.core.ratingSelection(path.toStdString());
            if (!selected) return std::unexpected(selected.error());
            if (!*selected || (track.localFile && ((*selected)->file != track.localFile->id.toStdString()
                    || (*selected)->version != track.localFile->placementVersion
                    || (*selected)->selectedSource != track.localFile->observed)))
                return std::unexpected(CoreError{CoreErrorCode::StaleRevision, "Choose a current accepted local recording"});
            page->recording = (*selected)->recording;
        }
        auto rows = snapshot.core.ratingDifferences(page->recording, split ? std::optional<std::string_view>(*split) : std::nullopt);
        if (!rows) return std::unexpected(rows.error());
        auto splits = snapshot.core.ratingSplits(page->recording);
        if (!splits) return std::unexpected(splits.error());
        page->rows = std::move(*rows);
        page->splits = std::move(*splits);
        return {};
    }, [page, reply](CoreResult<PairedCut> result) {
        if (!result) return reply({}, {}, {}, QString::fromStdString(result.error().detail));
        reply(std::move(page->recording), std::move(page->rows), std::move(page->splits), {});
    });
    if (!read) reply({}, {}, {}, QString::fromStdString(read.error().detail));
}

void RatingSyncService::splitRecording(std::string link, std::function<void(std::string, QString)> reply)
{
    using namespace muzaiten::domain;
    if (!m_coreOwner || m_stopping || !m_local) {
        reply({}, QStringLiteral("Core recording bindings are unavailable"));
        return;
    }
    const auto id = muzaiten::musicdata::TypeId::mint("link").format();
    auto sent = m_coreOwner->submit(this, {id, SplitRatingBinding{std::move(link)}, {}},
        [this, id, reply](CoreResult<CoreCommandOutcome> result) {
            if (!result) return reply({}, QString::fromStdString(result.error().detail));
            emit queueChanged();
            reply(id, {});
        });
    if (!sent) reply({}, QString::fromStdString(sent.error().detail));
}

void RatingSyncService::resolve(const muzaiten::domain::RatingReviewRow &row, bool apply, std::function<void(QString)> reply)
{
    using namespace muzaiten::domain;
    if (!m_coreOwner || m_stopping || !m_local || (apply && !row.version)) {
        reply(QStringLiteral("The selected file needs a current local capture"));
        return;
    }
    const auto id = muzaiten::musicdata::TypeId::mint("edit").format();
    using Action = ChangeRatingIntent::Action;
    CoreCommand command{id, ChangeRatingIntent{apply ? Action::Apply : Action::Cancel,
        row.target.id, row.attempt, apply ? row.version : std::nullopt, apply ? row.observedBasis : QByteArray{}}, {}};
    if (row.difference) command.body = ResolveRatingDifference{*row.difference, apply};
    auto sent = m_coreOwner->submit(this, std::move(command),
        [this, reply, apply](CoreResult<CoreCommandOutcome> result) {
            if (!result) return reply(QString::fromStdString(result.error().detail));
            if (apply) startCoreRatingWorker();
            emit queueChanged();
            reply({});
        });
    if (!sent) reply(QString::fromStdString(sent.error().detail));
}

bool RatingSyncService::legacySyncAvailable()
{
    if (!m_isolated) return true;
    emit notice(QStringLiteral("Choose a file under Rating tags → Pending rating writes"), 5000);
    return false;
}

void RatingSyncService::applyTrackRating(const Track &track, int rating, const QString &surface)
{
    if (m_stopping) return;
    if (m_isolated) {
        applyIsolatedRating(track, rating, [this](RatingEditAck result) {
            if (!result.error.isEmpty()) emit notice(QStringLiteral("Rating could not be saved. %1").arg(result.error), 10000);
        }, surface);
        return;
    }
    if (track.localFile || track.localCatalogue) {
        emit notice(QStringLiteral("Rating edits require the Core rating service"), 5000);
        return;
    }
    const auto old = m_database.trackRatingSnapshot(track.path);
    const bool ok = rating < 0 ? m_database.clearUserTrackRating(track.path) : m_database.setUserTrackRating(track.path, rating);
    if (!ok) { emit notice(QStringLiteral("Rating could not be saved: %1").arg(m_database.lastError()), 10000); return; }
    const bool queued = rating >= 0 ? m_database.setPendingTrackRatingWrite(track.path, rating, QStringLiteral("pending"))
                                    : m_database.clearPendingTrackRatingWrite(track.path);
    if (!queued) emit notice(QStringLiteral("Rating tag intent could not be saved: %1").arg(m_database.lastError()), 10000);
    Track eventTrack = track;
    if (eventTrack.musicBrainz.recordingId.isEmpty()) eventTrack.musicBrainz.recordingId = old.mbRecordingId;
    emit ratingEvent({eventTrack,old.hasUserRating,old.userRating0To100,old.effectiveRating0To100,rating,surface});
    const int effective = rating >= 0 ? rating : track.rating0To100;
    m_player.updateTrackRating(track.path,effective,rating >= 0);
    emit ratingChanged(track.path,effective,rating >= 0);
    emit queueChanged();
    if (rating >= 0 && m_local && queued) schedulePending();
}
void RatingSyncService::applyAlbumRating(const QString &artist, const QString &album, int rating)
{
    if (m_stopping) return;
    if (m_isolated) {
        emit notice(QStringLiteral("Album rating requires an explicit Core release selection"), 5000);
        return;
    }
    const bool ok = rating < 0 ? m_database.clearUserAlbumRating(artist,album) : m_database.setUserAlbumRating(artist,album,rating);
    if (ok) emit albumRatingChanged();
    else emit notice(QStringLiteral("Album rating could not be saved: %1").arg(m_database.lastError()),10000);
}
void RatingSyncService::start(QVector<Track> tracks, RatingTagSyncRequest::Scope scope)
{
    if (m_stopping || !legacySyncAvailable()) return;
    if (std::ranges::any_of(tracks, [](const Track &track) { return track.localFile || track.localCatalogue; })) {
        emit notice(QStringLiteral("Rating edits require the Core rating service"), 5000);
        return;
    }
    if (running()) {
        m_pending = true;
        emit notice(QStringLiteral("Rating tag sync already running; queued latest pending writes"), 5000);
        return;
    }
    if (tracks.isEmpty()) { emit notice(QStringLiteral("No rating tags to sync"),5000); return; }
    RatingTagSyncRequest request;
    request.scope = scope; request.tracks = std::move(tracks); request.linkRoots = m_database.linkRoots();
    auto *thread = new QThread(this);
    auto *worker = new RatingTagSyncWorker(m_databasePath,std::move(request));
    m_thread = thread; m_worker = worker;
    worker->moveToThread(thread);
    connect(thread,&QThread::started,worker,&RatingTagSyncWorker::run);
    connect(worker,&RatingTagSyncWorker::progress,this,[this](int checked,int total,const QString &) { emit progress(checked,total); });
    connect(worker,&RatingTagSyncWorker::finished,this,[this,thread](const RatingTagSyncSummary &summary,const QString &error) {
        m_worker = nullptr;
        for (const auto &update : summary.updates) {
            const auto current = m_database.trackRatingSnapshot(update.path);
            if (!current.found) continue;
            m_player.applyRatingSync(update.path,update.effectiveRating0To100);
            m_player.updateTrackRating(update.path,current.effectiveRating0To100,current.hasUserRating);
            emit ratingChanged(update.path,current.effectiveRating0To100,current.hasUserRating);
        }
        if (!summary.updates.isEmpty()) emit queueChanged();
        emit finished(summary,error);
        thread->quit();
    });
    connect(thread,&QThread::finished,worker,&QObject::deleteLater);
    connect(thread,&QThread::finished,thread,&QObject::deleteLater);
    connect(thread,&QThread::finished,this,[this] {
        m_thread = nullptr; m_worker = nullptr;
        if (m_stopping) { maybeEmitStopped(); return; }
        if (std::exchange(m_pending,false)) QTimer::singleShot(0,this,&RatingSyncService::retryPending);
    });
    thread->start();
}
void RatingSyncService::syncCurrentTrack()
{
    if (!legacySyncAvailable()) return;
    const auto track = m_player.currentTrack();
    if (!m_local || track.path.isEmpty() || track.effectiveRating0To100 < 0) {
        emit notice(QStringLiteral("No current local rated track to sync"), 5000);
        return;
    }
    start({track},RatingTagSyncRequest::Scope::Track);
}
void RatingSyncService::syncArtist(const QString &artist)
{
    if (!legacySyncAvailable()) return;
    if (!m_local || artist.isEmpty()) {
        emit notice(QStringLiteral("No current local artist to sync"), 5000);
        return;
    }
    QVector<Track> tracks;
    for (const auto &track : m_database.tracksWithUserRatings() + m_database.tracksWithPendingRatingWrites()) {
        if (track.albumArtistName == artist && std::none_of(tracks.cbegin(),tracks.cend(),[&track](const Track &queued) { return queued.path == track.path; })) tracks.append(track);
    }
    start(std::move(tracks),RatingTagSyncRequest::Scope::CurrentArtist);
}
void RatingSyncService::syncAll()
{
    if (legacySyncAvailable()) start(m_database.tracksWithUserRatings(), RatingTagSyncRequest::Scope::SavedRatedTracks);
}
void RatingSyncService::retryPending()
{
    if (legacySyncAvailable()) start(m_database.tracksWithPendingRatingWrites(), RatingTagSyncRequest::Scope::PendingWrites);
}
void RatingSyncService::schedulePending()
{
    if (!legacySyncAvailable()) return;
    emit notice(QStringLiteral("Queued rating tag write"), 3000);
    m_pending = true;
    QTimer::singleShot(0,this,[this] {
        if (m_stopping || running() || !std::exchange(m_pending,false)) return;
        retryPending();
    });
}
void RatingSyncService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true; m_pending = false;
    if (m_publication) {
        m_publication->shutdown();
    }
    if (m_worker) m_worker->cancel();
    maybeEmitStopped();
}
