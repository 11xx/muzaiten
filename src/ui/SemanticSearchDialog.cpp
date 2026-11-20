#include "ui/SemanticSearchDialog.h"

#include "core/HumanQuantity.h"
#include "db/Database.h"
#include "runtime/LibraryReader.h"
#include "features/FeatureStore.h"
#include "features/QueryEmbedding.h"
#include "features/QueryVectorCache.h"
#include "ui/AsyncUiWork.h"

#include <QElapsedTimer>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

namespace {

constexpr int kResultLimit = 50;
constexpr int kCandidateLimit = 500;
constexpr int kProviderTimeoutMs = 120'000;

struct FeatureRead {
    QueryVectorCache::Identity identity;
    std::shared_ptr<QHash<qint64, QVector<float>>> embeddings;
    QString error;
};

struct QueryVectorRead {
    QVector<float> vector;
    QString error;
    qint64 elapsedMs = 0;
    bool fromCache = false;
};

enum Column { ColRank = 0, ColScore, ColTitle, ColArtist, ColAlbum, ColYear, ColLength, ColFormat, ColRating, ColCount };

} // namespace

SemanticSearchDialog::SemanticSearchDialog(LibraryReader *reader, StoreFile settings, QString featuresDbPath, QWidget *parent)
    : QDialog(parent)
    , m_reader(reader)
    , m_settings(std::move(settings))
    , m_featuresDbPath(std::move(featuresDbPath))
{
    setWindowTitle(tr("Semantic search"));
    resize(980, 560);

    auto *layout = new QVBoxLayout(this);

    m_query = new QLineEdit(this);
    m_query->setPlaceholderText(tr("Describe the music: warm piano with brushed drums, aggressive breakbeats, ..."));
    m_query->setClearButtonEnabled(true);
    layout->addWidget(m_query);

    m_status = new QLabel(tr("Type a description and press Enter. Matching runs on the analyzed library."), this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    m_results = new QTreeWidget(this);
    m_results->setColumnCount(ColCount);
    m_results->setHeaderLabels({tr("#"), tr("Match"), tr("Title"), tr("Artist"), tr("Album"),
                                tr("Year"), tr("Length"), tr("Format"), tr("Rating")});
    m_results->setRootIsDecorated(false);
    m_results->setUniformRowHeights(true);
    m_results->setAlternatingRowColors(true);
    m_results->setAllColumnsShowFocus(true);
    m_results->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_results->header()->setStretchLastSection(false);
    m_results->header()->setSectionResizeMode(ColTitle, QHeaderView::Stretch);
    m_results->header()->setSectionResizeMode(ColArtist, QHeaderView::Stretch);
    m_results->header()->setSectionResizeMode(ColAlbum, QHeaderView::Stretch);
    layout->addWidget(m_results, 1);

    auto *buttons = new QHBoxLayout;
    m_playNow = new QPushButton(tr("Play now"), this);
    m_playNext = new QPushButton(tr("Play next"), this);
    m_enqueue = new QPushButton(tr("Add to queue"), this);
    for (QPushButton *button : {m_playNow, m_playNext, m_enqueue}) {
        button->setEnabled(false);
        buttons->addWidget(button);
    }
    buttons->addStretch(1);
    auto *close = new QPushButton(tr("Close"), this);
    buttons->addWidget(close);
    layout->addLayout(buttons);

    connect(m_query, &QLineEdit::returnPressed, this, &SemanticSearchDialog::submitQuery);
    connect(close, &QPushButton::clicked, this, &QDialog::close);
    connect(m_results, &QTreeWidget::itemSelectionChanged, this, [this]() {
        const bool any = !m_results->selectedItems().isEmpty();
        m_playNow->setEnabled(any);
        m_playNext->setEnabled(any);
        m_enqueue->setEnabled(any);
    });
    connect(m_results, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem *, int) {
        emitForSelection(&SemanticSearchDialog::playNowRequested);
    });
    connect(m_playNow, &QPushButton::clicked, this, [this]() {
        emitForSelection(&SemanticSearchDialog::playNowRequested);
    });
    connect(m_playNext, &QPushButton::clicked, this, [this]() {
        emitForSelection(&SemanticSearchDialog::playNextRequested);
    });
    connect(m_enqueue, &QPushButton::clicked, this, [this]() {
        emitForSelection(&SemanticSearchDialog::addToQueueRequested);
    });
}

SemanticSearchDialog::~SemanticSearchDialog()
{
    m_generation->fetch_add(1); // orphan any in-flight worker result
}

void SemanticSearchDialog::focusQuery()
{
    m_query->setFocus(Qt::ShortcutFocusReason);
    m_query->selectAll();
}

void SemanticSearchDialog::submitQuery()
{
    const QString text = m_query->text().trimmed();
    if (text.isEmpty()) {
        return;
    }
    if (!m_reader) return;
    const quint64 generation = m_generation->fetch_add(1) + 1;
    m_query->setEnabled(false);
    m_status->setText(tr("Searching \"%1\"...").arg(text));

    auto embeddingsSnapshot = m_embeddings;
    const auto cancellation = m_generation;
    // The feature store and the library are only reached through the reader's
    // lanes. The provider can spend its whole timeout here, so its call runs on
    // the dialog's work pool instead of holding a shared lane.
    m_reader->read(this, generation, [embeddingsSnapshot](LibraryReader::Stores &stores) {
        FeatureRead read;
        FeatureStore &features = stores.features;
        if (!features.isOpen()) {
            read.error = tr("No analyzed features found. Enable semantic analysis and run "
                            "Library > Audio analysis > Analyze library audio first.");
            return read;
        }

        if (features.schemaVersion() >= 5) {
            const auto activeGeneration = features.activeSemanticGeneration();
            if (activeGeneration.valid()) {
                read.identity = {activeGeneration.capability, activeGeneration.model,
                                 activeGeneration.checkpointSha256, activeGeneration.featureRevision,
                                 activeGeneration.vectorDimension};
            }
        }
        auto embeddings = embeddingsSnapshot;
        if (!embeddings) {
            const QVector<qint64> groupIds = features.contentGroupIds(1);
            QList<qint64> groupList;
            groupList.reserve(groupIds.size());
            for (qint64 groupId : groupIds) {
                groupList.push_back(groupId);
            }
            embeddings = std::make_shared<QHash<qint64, QVector<float>>>(
                features.embeddingsForGroups(groupList));
        }
        read.embeddings = embeddings;
        if (embeddings->isEmpty()) {
            read.error = tr("The feature store has no semantic embeddings yet. Enable semantic "
                            "analysis and run Library > Audio analysis > Analyze library audio.");
        }
        return read;
    }, [this, generation, text, cancellation](Async::Result<FeatureRead> result) {
        if (generation != m_generation->load()) return;
        if (!result.ok()) {
            QueryOutcome failed;
            failed.error = result.error.message;
            presentOutcome(generation, std::move(failed));
            return;
        }
        FeatureRead featureRead = std::move(*result.value);
        if (!featureRead.error.isEmpty()) {
            QueryOutcome failed;
            failed.error = std::move(featureRead.error);
            presentOutcome(generation, std::move(failed));
            return;
        }
        const QueryVectorCache::Identity identity = featureRead.identity;
        auto embeddings = std::move(featureRead.embeddings);
        AsyncUiWork::run(this, [text, identity, cancellation, generation, settings = m_settings, featuresPath = m_featuresDbPath] {
            QueryVectorRead read;
            QElapsedTimer timer;
            timer.start();
            if (identity.valid()) {
                QueryVectorCache cache(QueryVectorCache::defaultPath());
                read.vector = cache.lookup(identity, text);
                read.fromCache = !read.vector.isEmpty();
            }
            if (read.vector.isEmpty()) {
                const QueryEmbedding::Result embedded = QueryEmbedding::viaFeatures(text, settings, featuresPath, kProviderTimeoutMs,
                    [cancellation, generation] { return cancellation->load() != generation; });
                if (!embedded.ok()) {
                    read.error = embedded.error;
                    return read;
                }
                if (identity.valid()) {
                    const QJsonObject metadata = embedded.metadata;
                    const bool matches = metadata.value(QStringLiteral("capability")).toString() == identity.capability
                        && metadata.value(QStringLiteral("model")).toString() == identity.model
                        && metadata.value(QStringLiteral("checkpoint_sha256")).toString() == identity.checkpointSha256
                        && metadata.value(QStringLiteral("feature_revision")).toString() == identity.featureRevision
                        && metadata.value(QStringLiteral("dim")).toInt() == identity.vectorDimension;
                    if (!matches) {
                        read.error = tr("The provider's model no longer matches the analyzed library; "
                                        "run Library > Analyze library audio to refresh embeddings.");
                        return read;
                    }
                    QueryVectorCache cache(QueryVectorCache::defaultPath());
                    cache.store(identity, text, embedded.vector);
                }
                read.vector = embedded.vector;
            }
            read.elapsedMs = timer.elapsed();
            return read;
        }, [this, generation, embeddings = std::move(embeddings)](QueryVectorRead vectorRead) {
            if (generation != m_generation->load()) return;
            if (!vectorRead.error.isEmpty()) {
                QueryOutcome failed;
                failed.error = std::move(vectorRead.error);
                presentOutcome(generation, std::move(failed));
                return;
            }
            m_reader->read(this, generation,
                [vector = std::move(vectorRead.vector), embeddings, embedMs = vectorRead.elapsedMs,
                 fromCache = vectorRead.fromCache](LibraryReader::Stores &stores) {
                    QueryOutcome outcome;
                    FeatureStore &features = stores.features;
                    if (!features.isOpen()) {
                        outcome.error = tr("No analyzed features found. Enable semantic analysis and run "
                                           "Library > Audio analysis > Analyze library audio first.");
                        return outcome;
                    }

                    QElapsedTimer rankTimer;
                    rankTimer.start();
                    const QVector<SemanticSearchData::GroupScore> ranked =
                        SemanticSearchData::rankEmbeddings(vector, *embeddings, kCandidateLimit);

                    Database &db = stores.library;
                    const QHash<qint64, QString> pins = db.contentGroupPins();
                    QHash<qint64, QStringList> groupPaths;
                    QStringList paths;
                    for (const auto &candidate : ranked) {
                        QStringList choices;
                        if (!pins.value(candidate.groupId).isEmpty()) choices.push_back(pins.value(candidate.groupId));
                        choices += features.pathsInGroup(candidate.groupId);
                        groupPaths.insert(candidate.groupId, choices);
                        paths += choices;
                    }
                    paths.removeDuplicates();
                    QHash<QString, Track> tracks;
                    for (const Track &track : db.tracksForPaths(paths)) if (!track.path.isEmpty()) tracks.insert(track.path, track);
                    for (const auto &candidate : ranked) {
                        Track track;
                        for (const QString &path : groupPaths.value(candidate.groupId)) {
                            if (tracks.contains(path)) { track = tracks.value(path); break; }
                        }
                        if (track.path.isEmpty()) continue;
                        outcome.rows.push_back({track, candidate.groupId, candidate.score});
                        if (outcome.rows.size() >= kResultLimit) break;
                    }

                    outcome.embeddings = embeddings;
                    outcome.statusDetail = tr("%1 matches from %2 embeddings. Query %3 ms (%4), ranking %5 ms.")
                                               .arg(outcome.rows.size())
                                               .arg(QLocale().toString(static_cast<qlonglong>(embeddings->size())))
                                               .arg(embedMs)
                                               .arg(fromCache ? tr("cached") : tr("provider"))
                                               .arg(rankTimer.elapsed());
                    return outcome;
                }, [this, generation](Async::Result<QueryOutcome> rankedResult) {
                    if (generation != m_generation->load()) return;
                    if (rankedResult.ok()) presentOutcome(generation, std::move(*rankedResult.value));
                    else { QueryOutcome failed; failed.error = rankedResult.error.message; presentOutcome(generation, std::move(failed)); }
                });
        });
    });
}

void SemanticSearchDialog::presentOutcome(quint64 generation, QueryOutcome outcome)
{
    if (generation != m_generation->load()) {
        return; // superseded or closing
    }
    m_query->setEnabled(true);
    m_query->setFocus();
    if (outcome.embeddings) {
        m_embeddings = outcome.embeddings;
    }
    if (!outcome.error.isEmpty()) {
        m_status->setText(outcome.error);
        return;
    }

    m_rows = outcome.rows;
    m_results->clear();
    int rank = 0;
    for (const ResultRow &row : m_rows) {
        auto *item = new QTreeWidgetItem(m_results);
        ++rank;
        item->setText(ColRank, QString::number(rank));
        item->setText(ColScore, QString::number(row.score, 'f', 3));
        item->setTextAlignment(ColScore, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(ColTitle, row.track.title.isEmpty() ? row.track.filename : row.track.title);
        item->setText(ColArtist, row.track.artistName);
        item->setText(ColAlbum, row.track.albumTitle);
        item->setText(ColYear, SemanticSearchData::yearText(row.track.date));
        item->setText(ColLength, humanquantity::formatDuration(row.track.durationMs));
        item->setTextAlignment(ColLength, Qt::AlignRight | Qt::AlignVCenter);
        item->setText(ColFormat, SemanticSearchData::formatQuality(row.track));
        item->setText(ColRating, SemanticSearchData::starText(row.track.effectiveRating0To100));
        item->setToolTip(ColTitle, row.track.path);
    }
    for (int column : {ColRank, ColScore, ColYear, ColLength, ColFormat, ColRating}) {
        m_results->resizeColumnToContents(column);
    }
    m_status->setText(outcome.statusDetail);
    if (!m_rows.isEmpty()) {
        m_results->setCurrentItem(m_results->topLevelItem(0));
    }
}

QVector<Track> SemanticSearchDialog::selectedTracks() const
{
    QVector<Track> tracks;
    const QList<QTreeWidgetItem *> selected = m_results->selectedItems();
    tracks.reserve(selected.size());
    for (int i = 0; i < m_results->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_results->topLevelItem(i);
        if (item->isSelected() && i < m_rows.size()) {
            tracks.push_back(m_rows.at(i).track);
        }
    }
    return tracks;
}

void SemanticSearchDialog::emitForSelection(void (SemanticSearchDialog::*signal)(QVector<Track>))
{
    const QVector<Track> tracks = selectedTracks();
    if (!tracks.isEmpty()) {
        emit (this->*signal)(tracks);
    }
}
