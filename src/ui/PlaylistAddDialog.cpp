#include "ui/PlaylistAddDialog.h"

#include "db/SettingsMirror.h"
#include "runtime/LibraryReader.h"
#include "search/Exclusion.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchWorker.h"
#include "ui/SearchResultDelegate.h"
#include "ui/SearchResultsModel.h"
#include "ui/AsyncUiWork.h"

#include <QAbstractItemView>
#include <QEvent>
#include <QFrame>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QShowEvent>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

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
    connect(m_box, &QLineEdit::textChanged, this, [this]() { m_debounce->start(); });

    m_ranker.setConfig(m_rankConfig);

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
        m_status->setText(QStringLiteral("Loading index…"));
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
    m_box->selectAll();
    m_box->setFocus();
}

void PlaylistAddDialog::setEditContext(const QString &text)
{
    m_editHeader->setText(text);
    m_editHeader->setVisible(!text.isEmpty());
}

void PlaylistAddDialog::onDebounceTimeout()
{
    submitQuery();
}

void PlaylistAddDialog::submitQuery()
{
    if (m_worker == nullptr || !m_indexLoaded) {
        return;
    }
    const QString text = m_box->text().trimmed();
    ++m_queryId;
    m_worker->submitQuery(m_queryId, text, false);
    if (text.isEmpty()) {
        m_matchCount = 0;
        m_delegate->setQuery(Search::SearchQuery{}, false);
        m_model->clear();
        updateStatus();
        return;
    }
    m_delegate->setQuery(Search::SearchQuery::parse(text), false);
}

void PlaylistAddDialog::onIndexReady(int count)
{
    m_indexLoaded = true;
    m_totalIndexed = count;
    updateStatus();
    submitQuery();
}

void PlaylistAddDialog::onIndexError(const QString &error)
{
    m_status->setText(QStringLiteral("Index error: %1").arg(error));
}

void PlaylistAddDialog::setPreferredPaths(const QStringList &paths)
{
    m_preferredPaths = QSet<QString>(paths.cbegin(), paths.cend());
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
        m_model->setResults(std::move(ranked));
        if (m_model->rowCount() > 0) {
            m_list->scrollToTop();
            setCursorRow(0);
        } else {
            m_delegate->setCurrentRow(-1);
            m_list->viewport()->update();
        }
        updateStatus();
    });
}

void PlaylistAddDialog::updateStatus()
{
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
    const int cur = m_delegate->currentRow();
    const int next = std::clamp((cur < 0 ? 0 : cur) + delta, 0, rows - 1);
    setCursorRow(next);
}

void PlaylistAddDialog::setCursorRow(int row)
{
    m_delegate->setCurrentRow(row);
    const QModelIndex index = m_model->index(row, 0);
    m_list->setCurrentIndex(index);
    m_list->scrollTo(index, QAbstractItemView::EnsureVisible);
    m_list->viewport()->update();
}

void PlaylistAddDialog::chooseCurrent()
{
    const int row = m_delegate->currentRow();
    if (row < 0 || row >= m_model->rowCount()) {
        return;
    }
    const QVariant recVar = m_model->index(row, 0).data(SearchResultsModel::SearchRecordRole);
    if (!recVar.isValid()) {
        return;
    }
    const Track track = Search::trackFromRecord(qvariant_cast<Search::SearchRecord>(recVar));
    if (track.path.isEmpty()) {
        return;
    }
    if (m_selectionReader) {
        if (!track.localFile) {
            m_status->setText(QStringLiteral("Select a current Core library track"));
            return;
        }
        const auto queryId = m_queryId;
        m_selectionReader->localCatalogue(this, ++m_selectionRevision,
            {LibraryReader::CatalogueQuery::Page::Tracks, {}, {}, false, {track}},
            [this, queryId](auto result) {
                if (queryId != m_queryId || !isVisible() || result.status == Async::Status::Superseded) return;
                if (result.ok() && result.value->tracks.size() == 1) {
                    chooseValidated(result.value->tracks.front());
                } else {
                    m_model->clear();
                    m_status->setText(QStringLiteral("The selected Core catalogue file has changed"));
                }
            });
        return;
    }
    chooseValidated(track);
}

void PlaylistAddDialog::chooseValidated(const Track &track)
{
    emit itemChosen(track, m_box->text().trimmed());
    if (m_editMode) {
        accept();
        return;
    }
    // Ready the box for the next add. textChanged clears the results.
    m_box->clear();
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
