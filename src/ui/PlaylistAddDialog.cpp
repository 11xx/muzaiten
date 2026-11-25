#include "ui/PlaylistAddDialog.h"

#include "runtime/LibraryReader.h"
#include "search/Exclusion.h"
#include "search/ResultRanker.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchWorker.h"
#include "ui/SearchResultDelegate.h"
#include "ui/SearchResultsModel.h"
#include "ui/AsyncUiWork.h"

#include <QAbstractItemView>
#include <QEvent>
#include <QFrame>
#include <QHash>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QShowEvent>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace {
Search::SearchRecord resultRecord(const QModelIndex &index)
{
    return index.data(SearchResultsModel::SearchRecordRole).value<Search::SearchRecord>();
}

bool sameResult(const Search::SearchRecord &first, const Search::SearchRecord &second)
{
    return first.path == second.path && first.source == second.source
        && first.localFile == second.localFile && first.localCatalogue == second.localCatalogue;
}
}

PlaylistAddDialog::PlaylistAddDialog(const StoreFile &dbPath, const QString &playlistName, QWidget *parent,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
    : QDialog(parent)
    , m_playlistName(playlistName)
{
    setWindowTitle(QStringLiteral("Add to \"%1\"").arg(playlistName));
    setModal(true);
    resize(620, 560);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Edit-mode context line: what the row being edited expects. Hidden until
    // setEditContext() supplies text, so plain "Add to playlist" is unchanged.
    m_editHeader = new QLabel(this);
    m_editHeader->setTextFormat(Qt::PlainText);
    m_editHeader->setWordWrap(true);
    m_editHeader->setContentsMargins(8, 6, 8, 2);
    m_editHeader->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_editHeader->setVisible(false);
    layout->addWidget(m_editHeader);

    m_box = new QLineEdit(this);
    m_box->setPlaceholderText(QStringLiteral("Search to add…  RET adds & readies the next, C-/ undo, Esc closes"));
    m_box->setClearButtonEnabled(true);
    // Inset the text with setTextMargins, not setContentsMargins: the built-in
    // clear button is positioned by the style within the text-margin area, so a
    // widget contents-margin left it drawn over the right frame border instead.
    m_box->setTextMargins(8, 6, 8, 4);
    layout->addWidget(m_box);

    m_status = new QLabel(this);
    m_status->setContentsMargins(8, 0, 8, 4);
    layout->addWidget(m_status);

    auto *sep = new QFrame(this);
    sep->setFrameShape(QFrame::HLine);
    sep->setFrameShadow(QFrame::Sunken);
    layout->addWidget(sep);

    m_model = new SearchResultsModel(this);
    m_delegate = new SearchResultDelegate(this);
    m_list = new QListView(this);
    m_list->setModel(m_model);
    m_list->setItemDelegate(m_delegate);
    m_list->setUniformItemSizes(false);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_list->setFrameShape(QFrame::NoFrame);
    m_list->setFocusPolicy(Qt::NoFocus);  // keep keyboard focus in the box
    connect(m_list->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex &index) {
        m_delegate->setCurrentRow(index.row());
        m_list->viewport()->update();
    });
    connect(m_list, &QAbstractItemView::clicked, this, [this] {
        m_selectionMessage.clear();
        updateStatus();
    });
    // Double-click confirms, mirroring RET (adds, or in edit mode replaces & closes).
    connect(m_list, &QAbstractItemView::doubleClicked, this, [this](const QModelIndex &index) {
        if (index.isValid()) {
            setCursorRow(index.row());
            chooseCurrent();
        }
    });
    layout->addWidget(m_list, 1);

    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(20);
    connect(m_debounce, &QTimer::timeout, this, &PlaylistAddDialog::onDebounceTimeout);
    connect(m_box, &QLineEdit::textChanged, this, &PlaylistAddDialog::onQueryChanged);

    m_box->installEventFilter(this);

    qRegisterMetaType<QVector<Search::ExcludeRule>>();
    m_workerThread = new QThread;
    if (core)
        m_selectionReader = new LibraryReader({dbPath, {}, {}, {}}, core, this);
    m_worker = new Search::SearchWorker(dbPath, nullptr, {}, std::move(core));
    m_worker->moveToThread(m_workerThread);
    // The index streams in (cold) or loads from cache then refreshes in the
    // background; re-query on each so results stay current.
    connect(m_worker, &Search::SearchWorker::indexGrew, this, &PlaylistAddDialog::onIndexReady, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexLoaded, this, &PlaylistAddDialog::onIndexReady, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexRefreshed, this, &PlaylistAddDialog::onIndexReady, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexError, this, &PlaylistAddDialog::onIndexError, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::resultsReady, this, &PlaylistAddDialog::onResultsReady, Qt::QueuedConnection);
    connect(m_workerThread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_workerThread, &QThread::finished, m_workerThread, &QObject::deleteLater);
    m_workerThread->start();
    // Apply the saved exclude rules to the worker (same as the main search).
    QMetaObject::invokeMethod(m_worker, "setExclusions", Qt::QueuedConnection,
                              Q_ARG(QVector<Search::ExcludeRule>, m_rankConfig.excludes));

    updateStatus();
}

PlaylistAddDialog::~PlaylistAddDialog()
{
    ++m_queryId;
    if (m_workerThread != nullptr) {
        disconnect(m_worker, nullptr, this, nullptr);
        m_workerThread->requestInterruption();
        m_workerThread->quit();
        m_workerThread = nullptr;
        m_worker = nullptr;
    }
}

void PlaylistAddDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    // Results are wide (long paths/titles, extended metadata on the right), so span
    // nearly the whole parent window horizontally — leave a small gap for framing —
    // and re-center over it. Height keeps the designed default.
    if (QWidget *win = parentWidget() != nullptr ? parentWidget()->window() : nullptr) {
        constexpr int kSideGap = 24;  // small padding each side
        const int desired = std::max(620, win->width() - 2 * kSideGap);
        if (desired != width()) {
            resize(desired, height());
        }
        const QRect winGeo = win->geometry();
        move(winGeo.center().x() - width() / 2, geometry().y());
    }
    if (!m_indexLoaded && m_worker != nullptr) {
        QMetaObject::invokeMethod(m_worker, "buildIndex", Qt::QueuedConnection);
    }
    m_box->setFocus();
}

void PlaylistAddDialog::setAddedPaths(const QSet<QString> &paths)
{
    m_delegate->setAddedPaths(paths);
    m_list->viewport()->update();
}

void PlaylistAddDialog::setQueryText(const QString &query)
{
    m_box->setText(query);
    m_prefilledQuery = query;
    m_prefilledText = m_box->text();
    m_box->selectAll();
    m_box->setFocus();
}

void PlaylistAddDialog::setEditMode(bool editMode)
{
    m_editMode = editMode;
    setWindowTitle((m_editMode ? QStringLiteral("Edit match in \"%1\"") : QStringLiteral("Add to \"%1\""))
        .arg(m_playlistName));
    m_box->setPlaceholderText(m_editMode ? QStringLiteral("Search for a match…  Enter confirms")
        : QStringLiteral("Search to add…  RET adds & readies the next, C-/ undo, Esc closes"));
}

void PlaylistAddDialog::setEditContext(const QString &text)
{
    m_editHeader->setText(text);
    m_editHeader->setVisible(!text.isEmpty());
}

void PlaylistAddDialog::onQueryChanged()
{
    ++m_queryId;
    m_selectionMessage.clear();
    m_matchCount = 0;
    m_delegate->setQuery(Search::SearchQuery::parse(m_box->text().trimmed()), false);
    const int row = m_list->currentIndex().row();
    const bool keepCandidate = row >= 0 && row < m_originalCandidates.size();
    if (!keepCandidate) m_selectFirstResult = true;
    if (!m_searchResults.isEmpty()) {
        m_searchResults.clear();
        refreshRows(keepCandidate);
    }
    updateStatus();
    m_debounce->start();
}

void PlaylistAddDialog::onDebounceTimeout()
{
    submitQuery();
}

void PlaylistAddDialog::submitQuery()
{
    const QString text = m_box->text().trimmed();
    if (m_worker && m_indexLoaded && !text.isEmpty()) {
        m_worker->submitQuery(++m_queryId, text, false);
    }
}

void PlaylistAddDialog::onIndexReady(int count)
{
    m_indexLoaded = true;
    m_indexError.clear();
    m_totalIndexed = count;
    updateStatus();
    submitQuery();
}

void PlaylistAddDialog::onIndexError(const QString &error)
{
    m_indexError = error;
    updateStatus();
}

void PlaylistAddDialog::setPreferredPaths(const QStringList &paths)
{
    m_preferredPaths = QSet<QString>(paths.cbegin(), paths.cend());
}

void PlaylistAddDialog::setOriginalCandidatePaths(const QStringList &paths)
{
    if (!m_selectionReader) return;
    const auto revision = ++m_candidateRevision;
    m_originalCandidates.clear();
    m_originalCandidates.reserve(paths.size());
    QStringList lookups;
    lookups.reserve(paths.size());
    for (const auto &path : paths) {
        Search::SearchRecord candidate;
        candidate.path = path;
        if (path.startsWith(QStringLiteral("file:"), Qt::CaseInsensitive)) {
            auto uri = QUrl::fromEncoded(path.toUtf8(), QUrl::StrictMode);
            if (uri.isValid() && uri.isLocalFile() && !uri.hasQuery() && !uri.hasFragment()
                && uri.authority() == uri.host() && (uri.host().isEmpty() || uri.host() == QStringLiteral("localhost"))) {
                uri.setHost({});
                candidate.path = uri.toLocalFile();
            }
        }
        lookups.push_back(candidate.path);
        candidate.title = QStringLiteral("Checking original candidate…");
        m_originalCandidates.push_back({std::move(candidate)});
    }
    refreshRows(false);
    updateStatus();
    if (paths.isEmpty()) return;

    m_selectionReader->localPlaylistCandidates(m_list, revision, std::move(lookups), [this, revision](auto result) {
        if (revision != m_candidateRevision) return;
        QHash<QString, Search::SearchRecord> available;
        if (result.ok()) {
            for (const auto &track : *result.value) {
                if (track.localFile && track.localCatalogue && !track.localCatalogue->recording.isEmpty())
                    available.insert(track.path, Search::recordFromTrack(track));
            }
        }
        for (auto &candidate : m_originalCandidates) {
            const auto found = available.constFind(candidate.rec.path);
            if (found != available.cend()) candidate.rec = found.value();
            else candidate.rec.title = result.ok() ? QStringLiteral("Original candidate unavailable")
                : QStringLiteral("Could not check original candidate");
        }
        refreshRows();
        updateStatus();
    });
}

void PlaylistAddDialog::onResultsReady(quint64 queryId, QVector<Search::ScoredResult> results, int totalMatches)
{
    if (queryId != m_queryId) {
        return;
    }
    const quint64 resultRevision = ++m_resultRevision;
    const auto config = m_rankConfig;
    const auto preferred = m_preferredPaths;
    AsyncUiWork::run(this, [results = std::move(results), config, preferred]() mutable {
        Search::ResultRanker ranker;
        ranker.setConfig(config);
        ranker.sort(results);
        if (!preferred.isEmpty()) std::stable_partition(results.begin(), results.end(),
            [&preferred](const Search::ScoredResult &result) { return preferred.contains(result.rec.path); });
        return results;
    }, [this, queryId, resultRevision, totalMatches](QVector<Search::ScoredResult> ranked) {
        if (queryId != m_queryId || resultRevision != m_resultRevision) return;
        m_matchCount = totalMatches;
        m_searchResults = std::move(ranked);
        refreshRows();
        updateStatus();
    });
}

void PlaylistAddDialog::refreshRows(bool preserveCurrent)
{
    const auto previous = preserveCurrent ? m_list->currentIndex() : QModelIndex{};
    const bool wasCandidate = previous.isValid() && previous.row() < m_originalCandidates.size();
    const auto previousSearch = previous.isValid() && !wasCandidate ? resultRecord(previous) : Search::SearchRecord{};
    int currentRow = wasCandidate ? previous.row() : -1;

    auto rows = m_originalCandidates;
    rows.reserve(rows.size() + m_searchResults.size());
    QHash<QString, int> available;
    for (int row = 0; row < m_originalCandidates.size(); ++row) {
        const auto &candidate = m_originalCandidates[row].rec;
        if (candidate.localFile && !available.contains(candidate.path)) available.insert(candidate.path, row);
    }
    for (const auto &result : m_searchResults) {
        int row = available.value(result.rec.path, -1);
        if (row >= 0) {
            const auto &candidate = m_originalCandidates[row].rec;
            if (candidate.localFile != result.rec.localFile || !result.rec.localCatalogue
                || candidate.localCatalogue->recording != result.rec.localCatalogue->recording) row = -1;
        }
        if (previous.isValid() && !wasCandidate && sameResult(result.rec, previousSearch))
            currentRow = row >= 0 ? row : static_cast<int>(rows.size());
        if (row < 0) rows.push_back(result);
    }
    m_model->setResults(std::move(rows));
    m_delegate->setCurrentRow(-1);
    if (!preserveCurrent) m_selectFirstResult = true;
    if (currentRow < 0 && m_selectFirstResult && m_model->rowCount() > 0) currentRow = 0;
    if (currentRow >= 0) {
        m_selectFirstResult = false;
        setCursorRow(currentRow);
    } else if (previous.isValid() && m_selectionMessage.isEmpty()) {
        m_selectionMessage = QStringLiteral("The highlighted match is no longer available");
    }
    m_list->viewport()->update();
}

void PlaylistAddDialog::updateStatus()
{
    if (m_selectionPending) {
        m_status->setText(QStringLiteral("Checking the selected file…"));
        return;
    }
    if (!m_selectionMessage.isEmpty()) {
        m_status->setText(m_selectionMessage);
        return;
    }
    if (!m_indexError.isEmpty()) {
        m_status->setText(QStringLiteral("Index error: %1").arg(m_indexError));
        return;
    }
    if (!m_originalCandidates.isEmpty()) {
        auto caption = QStringLiteral("Original candidates (%1)").arg(m_originalCandidates.size());
        if (!m_box->text().trimmed().isEmpty()) {
            caption += m_indexLoaded ? QStringLiteral("  ·  %1 search matches").arg(m_matchCount)
                                     : QStringLiteral("  ·  Loading search index…");
        }
        m_status->setText(caption);
        return;
    }
    if (!m_indexLoaded) {
        m_status->setText(QStringLiteral("Loading index…"));
        return;
    }
    if (m_box->text().trimmed().isEmpty()) {
        m_status->setText(QStringLiteral("%1 tracks").arg(m_totalIndexed));
        return;
    }
    const int shown = m_model->rowCount();
    const QString countStr = m_matchCount > shown
        ? QStringLiteral("%1 of %2").arg(shown).arg(m_matchCount)
        : QString::number(m_matchCount);
    m_status->setText(QStringLiteral("%1 matches").arg(countStr));
}

void PlaylistAddDialog::moveCursor(int delta)
{
    const int rows = m_model->rowCount();
    if (rows == 0) {
        return;
    }
    const int cur = m_list->currentIndex().row();
    const int next = cur < 0 ? 0 : std::clamp(cur + delta, 0, rows - 1);
    setCursorRow(next);
    m_selectionMessage.clear();
    updateStatus();
}

void PlaylistAddDialog::setCursorRow(int row)
{
    const QModelIndex index = m_model->index(row, 0);
    m_list->setCurrentIndex(index);
    m_list->scrollTo(index, QAbstractItemView::EnsureVisible);
}

void PlaylistAddDialog::chooseCurrent()
{
    const auto index = m_list->currentIndex();
    if (m_selectionPending || !index.isValid()) return;
    const Track track = Search::trackFromRecord(resultRecord(index));
    const auto text = m_box->text();
    const auto query = m_editMode && text == m_prefilledText ? m_prefilledQuery : text.trimmed();
    const int row = index.row();
    const bool original = row < m_originalCandidates.size();
    if (track.path.isEmpty() && !original) {
        return;
    }
    if (m_selectionReader) {
        if (!track.localFile) {
            m_selectionMessage = original ? track.title : QStringLiteral("Select a current Core library track");
            updateStatus();
            return;
        }
        m_selectionPending = true;
        m_selectionMessage.clear();
        updateStatus();
        const auto candidateRevision = m_candidateRevision;
        m_selectionReader->localCatalogue(this, ++m_selectionRevision,
            {LibraryReader::CatalogueQuery::Page::Tracks, {}, {}, false, {track}, true, true},
            [this, query, row, original, candidateRevision](auto result) {
                m_selectionPending = false;
                if (!isVisible()) return;
                if (result.ok() && result.value->tracks.size() == 1) {
                    const auto &current = result.value->tracks.front();
                    if (current.localFile && current.localCatalogue && !current.localCatalogue->recording.isEmpty()) {
                        updateStatus();
                        chooseValidated(current, query);
                        return;
                    }
                }
                if (result.ok() && original && candidateRevision == m_candidateRevision) {
                    auto &candidate = m_originalCandidates[row].rec;
                    const auto path = candidate.path;
                    candidate = {};
                    candidate.path = path;
                    candidate.title = QStringLiteral("Original candidate unavailable");
                    refreshRows();
                }
                m_selectionMessage = result.ok() ? QStringLiteral("The selected Core catalogue file has changed")
                    : QStringLiteral("Could not check the selected file. Try again.");
                updateStatus();
            });
        return;
    }
    chooseValidated(track, query);
}

void PlaylistAddDialog::chooseValidated(const Track &track, const QString &query)
{
    emit itemChosen(track, query);
    if (m_editMode) {
        accept();
        return;
    }
    // Ready the box for the next add. textChanged clears the results.
    if (m_box->text().trimmed() == query) m_box->clear();
    m_box->setFocus();
}

bool PlaylistAddDialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched != m_box || event->type() != QEvent::KeyPress) {
        return QDialog::eventFilter(watched, event);
    }
    auto *ke = static_cast<QKeyEvent *>(event);
    const int key = ke->key();
    const bool ctrl = ke->modifiers() & Qt::ControlModifier;

    if (key == Qt::Key_Down || (ctrl && key == Qt::Key_N)) { moveCursor(+1); return true; }
    if (key == Qt::Key_Up   || (ctrl && key == Qt::Key_P)) { moveCursor(-1); return true; }
    if (key == Qt::Key_PageDown) { moveCursor(+8); return true; }
    if (key == Qt::Key_PageUp)   { moveCursor(-8); return true; }
    if (key == Qt::Key_Return || key == Qt::Key_Enter) { chooseCurrent(); return true; }
    if (ctrl && key == Qt::Key_Slash) { emit undoRequested(); return true; }
    if (key == Qt::Key_Escape || (ctrl && key == Qt::Key_G)) {
        if (!m_box->text().isEmpty()) {
            m_box->clear();  // first press clears the query
        } else {
            reject();        // empty box: close the modal
        }
        return true;
    }
    return QDialog::eventFilter(watched, event);
}

void PlaylistAddDialog::setRankConfig(const Search::RankConfig &config)
{
    m_rankConfig = config;
    if (m_worker) QMetaObject::invokeMethod(m_worker, "setExclusions", Qt::QueuedConnection,
        Q_ARG(QVector<Search::ExcludeRule>, config.excludes));
    submitQuery();
}
