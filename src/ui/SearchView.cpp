#include "ui/SearchView.h"

#include "core/Track.h"
#include "search/Exclusion.h"
#include "search/RankConfig.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchWorker.h"
#include "ui/IdleReleaseController.h"
#include "ui/OverlayScrollBar.h"
#include "ui/ReadFailureBanner.h"
#include "ui/SearchResultDelegate.h"
#include "ui/SearchResultsModel.h"
#include "ui/AsyncUiWork.h"
#include "ui/TrackMenuSections.h"

#include <QAbstractItemView>
#include <QClipboard>
#include <QEvent>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMouseEvent>
#include <QPalette>
#include <QScrollBar>
#include <QShowEvent>
#include <QSizePolicy>
#include <QStringList>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <utility>

Q_DECLARE_METATYPE(QVector<Search::ScoredResult>)
Q_DECLARE_METATYPE(Search::SearchRecord)
Q_DECLARE_METATYPE(Search::ScoredResult)

namespace {

void setSecondaryTextColor(QLabel *label, const QPalette &source)
{
    const QColor text = source.color(QPalette::WindowText);
    const QColor background = source.color(QPalette::Window);
    QPalette muted = label->palette();
    muted.setColor(QPalette::WindowText,
                   QColor((2 * text.red() + background.red()) / 3,
                          (2 * text.green() + background.green()) / 3,
                          (2 * text.blue() + background.blue()) / 3));
    label->setPalette(muted);
}

QString joinedTrackPaths(const QVector<Track> &tracks)
{
    QStringList paths;
    paths.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (!track.path.isEmpty()) {
            paths << track.path;
        }
    }
    return paths.join(QLatin1Char('\n'));
}

}

SearchView::SearchView(QWidget *parent, int idleReleaseMs, std::shared_ptr<const muzaiten::domain::CorePath> core)
    : QWidget(parent), m_core(std::move(core))
{
    setupUi(idleReleaseMs);
}

SearchView::~SearchView()
{
    teardownWorker();
}

void SearchView::setupUi(int idleReleaseMs)
{
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // Search box row
    auto *topBar = new QFrame(this);
    topBar->setFrameShape(QFrame::NoFrame);
    auto *topLayout = new QHBoxLayout(topBar);
    topLayout->setContentsMargins(8, 6, 8, 6);
    topLayout->setSpacing(6);

    m_searchBox = new QLineEdit(topBar);
    m_searchBox->setPlaceholderText(QStringLiteral("Search library…  (artist:, album:, title:, ext:, khz:, kbps:, rating:, …)"));
    m_searchBox->setClearButtonEnabled(true);
    topLayout->addWidget(m_searchBox, 1);

    m_statusLabel = new QLabel(topBar);
    m_statusLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    topLayout->addWidget(m_statusLabel);
    m_hiddenLabel = new QLabel(topBar);
    m_hiddenLabel->setObjectName(QStringLiteral("search.hiddenMatches"));
    setSecondaryTextColor(m_hiddenLabel, palette());
    m_hiddenLabel->hide();
    topLayout->addWidget(m_hiddenLabel);

    layout->addWidget(topBar);

    // Separator
    auto *sep = new QFrame(this);
    sep->setFrameShape(QFrame::HLine);
    sep->setFrameShadow(QFrame::Sunken);
    layout->addWidget(sep);

    m_failureBanner = new ReadFailureBanner(this);
    m_failureBanner->setObjectName(QStringLiteral("SearchReadFailureBanner"));
    connect(m_failureBanner, &ReadFailureBanner::retryRequested, this, [this]() {
        if (m_dbPath.isEmpty()) return;
        if (m_indexLoaded) forceRefresh();
        else ensureIndexLoaded(m_dbPath);
    });
    layout->addWidget(m_failureBanner);

    m_annotationFailureBanner = new ReadFailureBanner(this);
    m_annotationFailureBanner->setObjectName(QStringLiteral("SearchAnnotationFailureBanner"));
    connect(m_annotationFailureBanner, &ReadFailureBanner::retryRequested,
            this, &SearchView::annotationRetryRequested);
    layout->addWidget(m_annotationFailureBanner);

    // Results list
    m_resultList = new QListView(this);
    m_resultList->setUniformItemSizes(false);
    m_resultList->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_resultList->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_resultList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_resultList->setFrameShape(QFrame::NoFrame);
    m_resultList->setFocusPolicy(Qt::StrongFocus);
    m_resultList->setContextMenuPolicy(Qt::CustomContextMenu);
    // The cursor is driven explicitly; suppress Qt's type-ahead keyboard search.
    m_resultList->setTabKeyNavigation(false);

    m_model    = new SearchResultsModel(this);
    m_delegate = new SearchResultDelegate(this);
    m_resultList->setModel(m_model);
    m_resultList->setItemDelegate(m_delegate);

    OverlayScrollBar::install(m_resultList);

    layout->addWidget(m_resultList, 1);

    // Debounce timer — short, just to coalesce rapid keystrokes.
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(20);

    // Spinner timer — animates the status-label glyph while the index streams
    // in. (Queries against loaded data are instant, so there is no per-keystroke
    // spinner; this only runs during the streaming build.)
    m_spinnerTimer = new QTimer(this);
    m_spinnerTimer->setInterval(90);

    // Streaming re-run timer — while the index is still loading, batches arrive
    // faster than it is worth re-querying, so coalesce them: the current query
    // re-runs at most every kStreamRerunMs against the partial index (fzf-pipe
    // style live update), rather than once per batch.
    m_streamRerunTimer = new QTimer(this);
    m_streamRerunTimer->setSingleShot(true);
    m_streamRerunTimer->setInterval(80);

    // Transient "cache updated" note shown for a few seconds after a background
    // refresh completes, then cleared.
    m_cacheMsgTimer = new QTimer(this);
    m_cacheMsgTimer->setSingleShot(true);
    m_cacheMsgTimer->setInterval(4000);

    // Connections
    connect(m_searchBox, &QLineEdit::textChanged, this, &SearchView::onTextChanged);
    connect(m_debounce,  &QTimer::timeout,         this, &SearchView::onDebounceTimeout);
    connect(m_spinnerTimer, &QTimer::timeout,      this, &SearchView::onSpinnerTick);
    connect(m_streamRerunTimer, &QTimer::timeout,  this, &SearchView::submitQuery);
    connect(m_cacheMsgTimer, &QTimer::timeout,     this, [this] {
        m_cacheUpdatedRecently = false;
        updateStatusLabel();
    });

    connect(m_resultList, &QListView::doubleClicked, this, &SearchView::onDoubleClicked);
    connect(m_resultList, &QListView::customContextMenuRequested, this, &SearchView::showContextMenu);
    connect(m_model, &QAbstractItemModel::modelReset, this, [this] {
        if (m_model->rowCount() == 0) emit resultPathsLoaded({});
    });

    // Mirror the model's current index into the delegate so the cursor row is
    // always highlighted, even while the search box keeps keyboard focus.
    connect(m_resultList->selectionModel(), &QItemSelectionModel::currentChanged,
            this, [this](const QModelIndex &cur, const QModelIndex &) {
                m_delegate->setCurrentRow(cur.isValid() ? cur.row() : -1);
                m_resultList->viewport()->update();
            });
    connect(m_resultList->selectionModel(), &QItemSelectionModel::selectionChanged,
            this, [this](const QItemSelection &, const QItemSelection &) {
                m_resultList->viewport()->update();
            });

    // Intercept keys: the search box owns input, the list owns it after a click.
    m_searchBox->installEventFilter(this);
    m_resultList->installEventFilter(this);
    m_resultList->viewport()->installEventFilter(this);

    updateStatusLabel();

    // Free the resident index a while after the view is hidden (it's the bulk of
    // the app's heap for a large library), and rebuild it on return — but only if
    // it was actually freed, so quick re-opens stay instant.
    new IdleReleaseController(this,
                              [this] { releaseIdleResources(); },
                              [this] { if (!m_dbPath.isEmpty()) ensureIndexLoaded(m_dbPath); },
                              idleReleaseMs);
}

void SearchView::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange
     || event->type() == QEvent::ApplicationPaletteChange
     || event->type() == QEvent::StyleChange) {
        if (m_hiddenLabel) setSecondaryTextColor(m_hiddenLabel, palette());
        m_resultList->viewport()->update();
    }
}

bool SearchView::eventFilter(QObject *watched, QEvent *event)
{
    // Key handling on the search box (input mode) and the list (browse mode).
    if (watched == m_searchBox && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_S && ke->modifiers() == Qt::ControlModifier) {
            emit semanticSearchRequested();
            return true;
        }
        if (handleNavKey(ke)) {
            return true;
        }
        // Everything else (printable text, editing keys) goes to the line edit.
        return false;
    }

    if (watched == m_resultList && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        // In browse mode, '/' returns to the search box; Ctrl+S opens the
        // semantic describe-the-music search instead.
        if (ke->key() == Qt::Key_Slash && ke->modifiers() == Qt::NoModifier) {
            focusSearchBox();
            return true;
        }
        if (ke->key() == Qt::Key_S && ke->modifiers() == Qt::ControlModifier) {
            emit semanticSearchRequested();
            return true;
        }
        if (handleNavKey(ke)) {
            return true;
        }
        // Typing a printable character jumps back to the box and forwards it.
        const QString text = ke->text();
        if (!text.isEmpty() && text[0].isPrint()) {
            focusSearchBox();
            m_searchBox->setText(m_searchBox->text() + text);
            return true;
        }
        return false;
    }

    // Wheel + hover on the list viewport.
    if (watched == m_resultList->viewport()) {
        if (event->type() == QEvent::Wheel) {
            auto *we = static_cast<QWheelEvent *>(event);
            if (we->modifiers() & Qt::ControlModifier) {
                adjustRowHeight(we->angleDelta().y() > 0 ? 2 : -2);
                we->accept();
                return true;
            }
        }
        if (event->type() == QEvent::MouseMove) {
            const auto *me = static_cast<QMouseEvent *>(event);
            const QModelIndex idx = m_resultList->indexAt(me->pos());
            const int row = idx.isValid() ? idx.row() : -1;
            if (row != m_delegate->hoveredRow()) {
                m_delegate->setHoveredRow(row);
                m_resultList->viewport()->update();
            }
        }
        if (event->type() == QEvent::Leave) {
            m_delegate->setHoveredRow(-1);
            m_resultList->viewport()->update();
        }
    }

    return QWidget::eventFilter(watched, event);
}

// NOTE: the Keybinds-dialog reference for this view lives in
// ui/ViewKeyReferences.cpp — update it when changing keys here.
bool SearchView::handleNavKey(QKeyEvent *ke)
{
    const auto mods = ke->modifiers();
    const int key = ke->key();
    const bool ctrl = mods & Qt::ControlModifier;
    const int pageStep = std::max(1, m_resultList->height() / std::max(1, m_delegate->rowHeight() > 0
                                                                        ? m_delegate->rowHeight()
                                                                        : 64));

    // Force refresh
    if (key == Qt::Key_F5) { forceRefresh(); return true; }

    // Navigation (cursor moves without disturbing marks)
    if (key == Qt::Key_Down  || (ctrl && key == Qt::Key_N)) { moveCursor(+1); return true; }
    if (key == Qt::Key_Up    || (ctrl && key == Qt::Key_P)) { moveCursor(-1); return true; }
    if (key == Qt::Key_PageDown) { moveCursor(+pageStep); return true; }
    if (key == Qt::Key_PageUp)   { moveCursor(-pageStep); return true; }
    if (key == Qt::Key_Home && !ctrl) { moveCursor(-1000000000); return true; }
    if (key == Qt::Key_End  && !ctrl) { moveCursor(+1000000000); return true; }

    // Activate (Enter = queue, Alt+Enter = play now)
    if (key == Qt::Key_Return || key == Qt::Key_Enter) {
        activateSelection(mods & Qt::AltModifier);
        return true;
    }

    // Multi-select marks
    if (key == Qt::Key_Tab) { toggleMarkAtCursor(); moveCursor(+1); return true; }
    if (ctrl && key == Qt::Key_Space) { toggleMarkAtCursor(); return true; }
    if (ctrl && key == Qt::Key_A) { m_resultList->selectAll(); return true; }
    // Browse mode only: while the search box has focus, 'a' must type normally.
    if (mods == Qt::NoModifier && key == Qt::Key_A && m_resultList->hasFocus()) {
        const QVector<Track> tracks = selectedTracks();
        if (!tracks.isEmpty()) { emit addToPlaylistRequested(tracks); }
        return true;
    }

    // Fuzzy toggle
    if (ctrl && key == Qt::Key_F) { toggleFuzzyMode(); return true; }

    // Escape / Ctrl+G: two-stage — clear text, then release input focus.
    if (key == Qt::Key_Escape || (ctrl && key == Qt::Key_G)) { escapeOrClear(); return true; }

    return false;
}

void SearchView::focusSearchBox()
{
    m_searchBox->setFocus();
    m_searchBox->deselect();
    m_searchBox->setCursorPosition(static_cast<int>(m_searchBox->text().length()));
}

void SearchView::releaseInputFocus()
{
    // Move focus to the list so window shortcuts (1/2/3) work, and '/' / Ctrl+P/N
    // navigation stays available.
    m_resultList->setFocus();
}

void SearchView::escapeOrClear()
{
    if (!m_searchBox->text().isEmpty()) {
        m_searchBox->clear();          // first press: clear the query
    } else {
        releaseInputFocus();           // second press: leave input mode
    }
}

void SearchView::ensureIndexLoaded(const StoreFile &dbPath)
{
    m_dbPath = dbPath;
    setupWorker(dbPath);
    if (m_indexLoaded || m_indexStreaming) return;
    m_indexStreaming = true;
    m_spinnerTimer->start();
    updateStatusLabel();
    QMetaObject::invokeMethod(m_worker, "buildIndex", Qt::QueuedConnection);
}

void SearchView::invalidateIndex(const StoreFile &dbPath, bool forceRefresh)
{
    m_dbPath = dbPath;
    if (!m_worker) return;
    if (m_core && forceRefresh) {
        m_worker->supersedeBuild();
    }
    if (m_indexLoaded) {
        // Preserve confirmed results while refreshing so a failed refresh
        // keeps the last confirmed view intact.
        m_indexRefreshing = true;
    } else {
        if (m_core) {
            ++m_queryId;
            m_model->clear();
        }
        m_indexStreaming = true;
        m_totalIndexed = 0;
        m_hiddenMatchCount = 0;
    }
    m_spinnerTimer->start();
    updateStatusLabel();
    QMetaObject::invokeMethod(m_worker, forceRefresh ? "rebuildIndex" : "buildIndex", Qt::QueuedConnection);
}

void SearchView::forceRefresh()
{
    if (m_dbPath.isEmpty()) return;
    m_statusLabel->setText(QStringLiteral("Refreshing…"));
    invalidateIndex(m_dbPath, true);
}

void SearchView::updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject,
                                   bool persistCache)
{
    if (m_model) {
        m_model->updateTrackRating(path, rating0To100, recordingSubject);
    }
    if (m_worker) {
        QMetaObject::invokeMethod(m_worker, "updateTrackRating", Qt::QueuedConnection,
                                  Q_ARG(QString, path),
                                  Q_ARG(int, rating0To100),
                                  Q_ARG(QString, recordingSubject),
                                  Q_ARG(bool, persistCache));
    }
}

void SearchView::setRankConfig(const Search::RankConfig &config)
{
    m_rankConfig = config;
    m_ranker.setConfig(config);
    if (m_worker) {
        QMetaObject::invokeMethod(m_worker, "setExclusions", Qt::QueuedConnection,
                                  Q_ARG(QVector<Search::ExcludeRule>, m_rankConfig.excludes));
    }
    submitQuery(); // re-run with the new ranking + exclusions
}

void SearchView::setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver)
{
    m_trackFlagResolver = std::move(resolver);
}

void SearchView::setSearchReadBudgets(qsizetype browseMemoryBytes, qsizetype maxRecords)
{
    m_readBudgets = std::make_pair(browseMemoryBytes, maxRecords);
    if (m_worker) {
        m_worker->setReadBudgets({browseMemoryBytes, maxRecords});
    }
}

void SearchView::setAnnotationLoadError(const Async::Error &error, bool refreshFailed)
{
    if (m_annotationFailureBanner != nullptr) {
        m_annotationFailureBanner->showError(error, refreshFailed);
    }
}

void SearchView::clearAnnotationLoadError()
{
    if (m_annotationFailureBanner != nullptr) {
        m_annotationFailureBanner->clearError();
    }
}

bool SearchView::hasAnnotationLoadError() const
{
    return m_annotationFailureBanner != nullptr && m_annotationFailureBanner->hasError();
}

QStringList SearchView::resultPaths() const
{
    QStringList paths;
    if (m_model == nullptr) {
        return paths;
    }
    paths.reserve(m_model->rowCount());
    for (int row = 0; row < m_model->rowCount(); ++row) {
        const Track track = trackAt(m_model->index(row, 0));
        if (!track.path.isEmpty()) {
            paths.push_back(track.path);
        }
    }
    return paths;
}

bool SearchView::hasLoadError() const
{
    return m_failureBanner != nullptr && m_failureBanner->hasError();
}

void SearchView::setupWorker(const StoreFile &dbPath)
{
    if (m_worker) return;
    m_dbPath = dbPath;
    qRegisterMetaType<QVector<Search::ExcludeRule>>();
    qRegisterMetaType<Async::Error>();
    m_workerThread = new QThread;
    m_worker = new Search::SearchWorker(dbPath, nullptr, {}, m_core);
    if (m_readBudgets.has_value()) {
        m_worker->setReadBudgets({m_readBudgets->first, m_readBudgets->second});
    }
    m_worker->moveToThread(m_workerThread);
    // Push any exclusions already configured before the worker existed.
    if (!m_rankConfig.excludes.isEmpty()) {
        QMetaObject::invokeMethod(m_worker, "setExclusions", Qt::QueuedConnection,
                                  Q_ARG(QVector<Search::ExcludeRule>, m_rankConfig.excludes));
    }

    connect(m_worker, &Search::SearchWorker::indexGrew,
            this, &SearchView::onIndexGrew, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexLoaded,
            this, &SearchView::onIndexLoaded, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexRefreshing,
            this, &SearchView::onIndexRefreshing, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexRefreshed,
            this, &SearchView::onIndexRefreshed, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::indexFailed,
            this, &SearchView::onIndexFailed, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::cacheDecision, this, [this](const QString &reason, qint64 revision) {
        m_statusLabel->setToolTip(QStringLiteral("Search cache: %1. Source revision: %2").arg(reason).arg(revision));
    });
    connect(m_worker, &Search::SearchWorker::resultsReady,
            this, &SearchView::onResultsReady, Qt::QueuedConnection);
    connect(m_worker, &Search::SearchWorker::ratingsUpdated, this, [this] {
        if (m_indexLoaded && !m_searchBox->text().trimmed().isEmpty()) {
            submitQuery();
        }
    }, Qt::QueuedConnection);

    connect(m_workerThread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_workerThread, &QThread::finished, m_workerThread, &QObject::deleteLater);
    m_workerThread->start();
}

void SearchView::teardownWorker()
{
    ++m_queryId;
    if (m_workerThread) {
        if (m_worker) disconnect(m_worker, nullptr, this, nullptr);
        m_workerThread->requestInterruption();
        m_workerThread->quit();
        m_workerThread = nullptr;
        m_worker = nullptr;
    }
}

void SearchView::releaseIdleResources()
{
    if (m_worker) {
        if (m_core) m_worker->supersedeBuild();
        QMetaObject::invokeMethod(m_worker, "clearIndex", Qt::QueuedConnection);
    }
    m_indexLoaded = false;
    m_indexStreaming = false;
    m_indexRefreshing = false;
    m_cacheUpdatedRecently = false;
    m_spinnerTimer->stop();
    m_streamRerunTimer->stop();
    m_cacheMsgTimer->stop();
    m_totalIndexed = 0;
    m_hiddenMatchCount = 0;
    QSizePolicy hiddenPolicy = m_hiddenLabel->sizePolicy();
    hiddenPolicy.setRetainSizeWhenHidden(false);
    m_hiddenLabel->setSizePolicy(hiddenPolicy);
    m_hiddenLabel->clear();
    m_hiddenLabel->hide();
    m_model->clear();
    if (m_failureBanner != nullptr) {
        m_failureBanner->clearError();
    }
    clearAnnotationLoadError();
}

void SearchView::onTextChanged()
{
    ++m_queryId;
    clearAnnotationLoadError();
    m_hiddenMatchCount = 0;
    if (m_searchBox->text().trimmed().isEmpty()) {
        QSizePolicy hiddenPolicy = m_hiddenLabel->sizePolicy();
        hiddenPolicy.setRetainSizeWhenHidden(false);
        m_hiddenLabel->setSizePolicy(hiddenPolicy);
        m_hiddenLabel->clear();
    }
    m_hiddenLabel->hide();
    m_debounce->start(); // restart the debounce
}

void SearchView::onDebounceTimeout()
{
    submitQuery();
}

void SearchView::submitQuery()
{
    if (!m_worker || !m_indexLoaded) return;
    const QString text = m_searchBox->text().trimmed();
    ++m_queryId;
    m_hiddenMatchCount = 0;
    m_hiddenLabel->hide();
    m_submittedQueryText = text;
    m_submittedFuzzyMode = m_fuzzyMode;
    m_worker->submitQuery(m_queryId, text, m_fuzzyMode);
    if (text.isEmpty()) {
        ++m_resultRevision;
        m_matchCount = 0;
        m_delegate->setQuery(Search::SearchQuery{}, m_fuzzyMode);
        m_model->clear();
        updateStatusLabel();
        return;
    }
}

void SearchView::onIndexGrew(int count)
{
    // A batch landed. Queries can now run against the partial index; the first
    // batch flips us to "queryable". Re-run the active query, throttled, so the
    // result list grows live as the rest streams in (spinner stays up).
    const bool firstBatch = !m_indexLoaded;
    m_indexLoaded = true;
    m_totalIndexed = count;
    m_hiddenMatchCount = 0;
    if (m_failureBanner != nullptr) {
        m_failureBanner->clearError();
    }
    updateStatusLabel();
    if (firstBatch) {
        submitQuery(); // first results immediately; later batches are coalesced
    } else if (!m_searchBox->text().trimmed().isEmpty() && !m_streamRerunTimer->isActive()) {
        m_streamRerunTimer->start(); // coalesce this and the next ~80ms of batches
    }
}

void SearchView::onIndexLoaded(int count)
{
    // Index queryable: a cold build finished, or a (possibly stale) cache loaded
    // instantly. If a background refresh is still running, leave its spinner up.
    m_indexLoaded = true;
    m_indexStreaming = false;
    m_indexRefreshing = false;
    m_totalIndexed = count;
    m_hiddenMatchCount = 0;
    m_streamRerunTimer->stop();
    m_spinnerTimer->stop();
    if (m_failureBanner != nullptr) {
        m_failureBanner->clearError();
    }
    updateStatusLabel();
    submitQuery();
}

void SearchView::onIndexRefreshing()
{
    // The cached index is being rebuilt quietly in the background while it keeps
    // serving queries; show a small secondary spinner, not the main one.
    m_indexRefreshing = true;
    m_cacheUpdatedRecently = false;
    m_cacheMsgTimer->stop();
    if (!m_spinnerTimer->isActive()) {
        m_spinnerTimer->start();
    }
    updateStatusLabel();
}

void SearchView::onIndexRefreshed(int count)
{
    // Fresh index swapped in. Stop the secondary spinner, flash "cache updated"
    // for a few seconds, and re-run the query so just-added tracks show up.
    m_indexLoaded = true;
    m_indexStreaming = false;
    m_indexRefreshing = false;
    m_totalIndexed = count;
    m_hiddenMatchCount = 0;
    m_spinnerTimer->stop();
    if (m_failureBanner != nullptr) {
        m_failureBanner->clearError();
    }
    m_cacheUpdatedRecently = true;
    m_cacheMsgTimer->start();
    updateStatusLabel();
    submitQuery();
}

void SearchView::onSpinnerTick()
{
    ++m_spinnerFrame;
    updateStatusLabel();
}

void SearchView::onIndexError(const QString &error)
{
    onIndexFailed(Async::classifyStorageMessage(error, QStringLiteral("search_index")));
}

void SearchView::onIndexFailed(const Async::Error &error)
{
    if (error.kind == Async::ErrorKind::Cancelled) {
        return;
    }
    Async::recordDiagnostic(QStringLiteral("search"), error);
    m_indexStreaming = false;
    m_indexRefreshing = false;
    m_spinnerTimer->stop();
    m_streamRerunTimer->stop();
    if (m_failureBanner != nullptr) {
        m_failureBanner->showError(error, m_indexLoaded);
    }
    if (!m_indexLoaded) {
        m_hiddenMatchCount = 0;
        QSizePolicy hiddenPolicy = m_hiddenLabel->sizePolicy();
        hiddenPolicy.setRetainSizeWhenHidden(false);
        m_hiddenLabel->setSizePolicy(hiddenPolicy);
        m_hiddenLabel->clear();
        m_hiddenLabel->hide();
        m_statusLabel->setText(QStringLiteral("Index error: %1").arg(Async::formatErrorSummary(error)));
    } else {
        updateStatusLabel();
    }
}

void SearchView::onResultsReady(quint64 queryId, QVector<Search::ScoredResult> results,
                                int totalMatches, int hiddenMatches)
{
    if (queryId != m_queryId) return; // stale result from a superseded query

    const quint64 resultRevision = ++m_resultRevision;
    const auto config = m_rankConfig;
    const QString queryText = m_submittedQueryText;
    const bool fuzzy = m_submittedFuzzyMode;
    AsyncUiWork::run(this, [results = std::move(results), config]() mutable {
        Search::ResultRanker ranker;
        ranker.setConfig(config);
        ranker.sort(results);
        return results;
    }, [this, queryId, resultRevision, totalMatches, hiddenMatches, queryText, fuzzy](QVector<Search::ScoredResult> ranked) {
        if (queryId != m_queryId || resultRevision != m_resultRevision) return;
        m_matchCount = totalMatches;
        m_hiddenMatchCount = hiddenMatches;
        m_delegate->setQuery(Search::SearchQuery::parse(queryText), fuzzy);
        m_model->setResults(std::move(ranked));

        if (m_model->rowCount() != 0) {
            emit resultPathsLoaded(resultPaths());
        } else {
            clearAnnotationLoadError();
        }

        // Keyboard navigation starts at the first result without a mark.
        if (m_model->rowCount() > 0) {
            m_resultList->scrollToTop();
            setCursorRow(0, /*select=*/false);
        } else {
            m_delegate->setCurrentRow(-1);
        }
        updateStatusLabel();
    });
}

void SearchView::updateStatusLabel()
{
    const bool showHidden = m_indexLoaded && m_hiddenMatchCount > 0
        && !m_searchBox->text().trimmed().isEmpty();
    QSizePolicy hiddenPolicy = m_hiddenLabel->sizePolicy();
    if (showHidden) {
        hiddenPolicy.setRetainSizeWhenHidden(true);
        m_hiddenLabel->setSizePolicy(hiddenPolicy);
        m_hiddenLabel->setText(QStringLiteral("· %1 hidden by exclusions").arg(m_hiddenMatchCount));
    } else {
        hiddenPolicy.setRetainSizeWhenHidden(false);
        m_hiddenLabel->setSizePolicy(hiddenPolicy);
        m_hiddenLabel->clear();
    }
    m_hiddenLabel->setVisible(showHidden);
    // Animated spinner glyph, shown while the index streams in (cold start) or a
    // background cache-refresh runs — never per keystroke (queries are instant).
    static const QString kSpinnerFrames = QString::fromUtf8("⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏");
    const QString glyph = kSpinnerFrames.at(m_spinnerFrame % static_cast<int>(kSpinnerFrames.size()));
    const QString spin = m_indexStreaming ? glyph + QStringLiteral("  ") : QString();

    // Secondary segment: quiet background-refresh indicator, then a brief note.
    const QString aside = m_indexRefreshing
        ? QStringLiteral("  ·  %1 updating index").arg(glyph)
        : (m_cacheUpdatedRecently ? QStringLiteral("  ·  cache updated") : QString());

    if (!m_indexLoaded) {
        m_statusLabel->setText(spin + QStringLiteral("Loading library…"));
        return;
    }
    const QString modeStr = m_fuzzyMode ? QStringLiteral("fuzzy") : QStringLiteral("exact");
    if (m_searchBox->text().isEmpty()) {
        m_statusLabel->setText(QStringLiteral("%1%2 tracks  ·  %3%4").arg(spin).arg(m_totalIndexed).arg(modeStr, aside));
    } else {
        const int shown = m_model->rowCount();
        const QString countStr = (m_matchCount > shown)
            ? QStringLiteral("%1 of %2").arg(shown).arg(m_matchCount)  // capped display
            : QString::number(m_matchCount);
        m_statusLabel->setText(QStringLiteral("%1%2 / %3  ·  %4%5")
                                    .arg(spin, countStr).arg(m_totalIndexed).arg(modeStr, aside));
    }
}

void SearchView::moveCursor(int delta)
{
    const int rows = m_model->rowCount();
    if (rows == 0) return;
    const QModelIndex cur = m_resultList->currentIndex();
    const int row = cur.isValid() ? cur.row() : 0;
    setCursorRow(std::clamp(row + delta, 0, rows - 1), /*select=*/false);
}

void SearchView::setCursorRow(int row, bool select)
{
    const QModelIndex idx = m_model->index(row, 0);
    if (!idx.isValid()) return;
    auto *sm = m_resultList->selectionModel();
    sm->setCurrentIndex(idx, select ? QItemSelectionModel::ClearAndSelect
                                     : QItemSelectionModel::NoUpdate);
    m_resultList->scrollTo(idx, QAbstractItemView::EnsureVisible);
}

void SearchView::toggleMarkAtCursor()
{
    const QModelIndex cur = m_resultList->currentIndex();
    if (!cur.isValid()) return;
    m_resultList->selectionModel()->select(cur, QItemSelectionModel::Toggle);
}

Track SearchView::trackAt(const QModelIndex &index) const
{
    if (!index.isValid()) return {};
    const auto recVar = index.data(SearchResultsModel::SearchRecordRole);
    if (!recVar.isValid()) return {};
    return Search::trackFromRecord(qvariant_cast<Search::SearchRecord>(recVar));
}

QVector<Track> SearchView::selectedTracks() const
{
    const QModelIndexList selected = m_resultList->selectionModel()->selectedRows(0);
    QVector<int> rows;
    if (selected.isEmpty()) {
        if (m_resultList->currentIndex().isValid()) {
            rows.push_back(m_resultList->currentIndex().row());
        }
    } else {
        rows.reserve(selected.size());
        for (const QModelIndex &index : selected) {
            rows.push_back(index.row());
        }
        std::sort(rows.begin(), rows.end());
    }

    QVector<Track> tracks;
    tracks.reserve(rows.size());
    for (const int row : rows) {
        const Track track = trackAt(m_model->index(row, 0));
        if (!track.path.isEmpty()) {
            tracks.push_back(track);
        }
    }
    return tracks;
}

QVector<Track> SearchView::tracksForAction(const QModelIndex &clicked) const
{
    auto *sm = m_resultList->selectionModel();
    if (clicked.isValid() && sm->isSelected(clicked)) {
        return selectedTracks();  // act on the whole multi-selection
    }
    if (clicked.isValid()) {
        const Track t = trackAt(clicked);
        return t.path.isEmpty() ? QVector<Track>{} : QVector<Track>{t};
    }
    return selectedTracks();
}

void SearchView::activateSelection(bool playNow)
{
    const QVector<Track> tracks = selectedTracks();
    if (tracks.isEmpty()) return;
    if (playNow) {
        emit playNowRequested(tracks);
    } else {
        emit addToQueueRequested(tracks);
    }
}

void SearchView::onDoubleClicked(const QModelIndex &index)
{
    const QVector<Track> tracks = tracksForAction(index);
    if (!tracks.isEmpty()) {
        emit playNowRequested(tracks);
    }
}

void SearchView::showContextMenu(const QPoint &pos)
{
    const QModelIndex idx = m_resultList->indexAt(pos);
    if (!idx.isValid()) {
        QMenu menu(this);
        QAction *clearSearch = menu.addAction(QStringLiteral("Clear search"));
        clearSearch->setEnabled(!m_searchBox->text().isEmpty());
        connect(clearSearch, &QAction::triggered, m_searchBox, &QLineEdit::clear);
        QAction *searchRanking = menu.addAction(QStringLiteral("Search ranking…"));
        connect(searchRanking, &QAction::triggered, this, [this]() {
            emit searchRankingRequested();
        });
        QAction *rebuildIndex = menu.addAction(QStringLiteral("Rebuild search index"));
        rebuildIndex->setEnabled(!m_dbPath.isEmpty());
        connect(rebuildIndex, &QAction::triggered, this, &SearchView::forceRefresh);
        menu.exec(m_resultList->viewport()->mapToGlobal(pos));
        return;
    }

    const Track single = trackAt(idx);
    const QVector<Track> targets = tracksForAction(idx);
    if (targets.isEmpty()) return;

    QMenu menu(this);
    const auto allFlagged = [this, &targets](const QString &flag) -> std::optional<bool> {
        if (targets.isEmpty() || !m_trackFlagResolver) {
            return std::nullopt;
        }
        bool allTrue = true;
        for (const Track &candidate : targets) {
            if (candidate.path.isEmpty()) {
                return std::nullopt;
            }
            const std::optional<bool> value = m_trackFlagResolver(candidate, flag);
            if (!value.has_value()) {
                return std::nullopt;
            }
            allTrue = allTrue && *value;
        }
        return allTrue;
    };
    const auto setFlagForTargets = [this, targets](const QString &flag, bool on) {
        for (const Track &track : targets) {
            if (!track.path.isEmpty()) {
                emit trackFlagChanged(track, flag, on);
            }
        }
    };
    TrackMenuSections::Callbacks callbacks;
    callbacks.playNow = [this, targets]() { emit playNowRequested(targets); };
    callbacks.playNext = [this, targets]() { emit playNextRequested(targets); };
    callbacks.addToQueue = [this, targets]() { emit addToQueueRequested(targets); };
    if (m_queueIsPlaylistSourced) {
        callbacks.playNextTemporary = [this, targets]() { emit playNextTemporaryRequested(targets); };
        callbacks.addToQueueTemporary = [this, targets]() { emit addToQueueTemporaryRequested(targets); };
    }
    callbacks.addToPlaylist = [this, targets]() { emit addToPlaylistRequested(targets); };
    callbacks.startRadio = [this, targets]() { emit startRadioRequested(targets); };
    callbacks.setNeverRadio = [setFlagForTargets](bool on) { setFlagForTargets(QStringLiteral("never_radio"), on); };
    callbacks.setNoLearn = [setFlagForTargets](bool on) { setFlagForTargets(QStringLiteral("no_learn"), on); };
    callbacks.findInLibrary = [this, single]() { emit findInLibraryRequested(single); };
    callbacks.openContainingDirectory = [this, single]() { emit findFileRequested(single); };
    callbacks.copyPath = [targets]() { QGuiApplication::clipboard()->setText(joinedTrackPaths(targets)); };
    callbacks.properties = [this, single]() { emit propertiesRequested(single); };
    TrackMenuSections::State state;
    state.trackCount = static_cast<int>(targets.size());
    state.neverRadioChecked = allFlagged(QStringLiteral("never_radio"));
    state.noLearnChecked = allFlagged(QStringLiteral("no_learn"));
    TrackMenuSections::appendTrackSections(menu, callbacks, state);
    if (targets.size() == 1) emit personalMenuRequested(menu, single);
    if (single.localFile) {
        auto *ratingMenu = menu.addMenu(QStringLiteral("Rating"));
        connect(ratingMenu->addAction(QStringLiteral("Clear rating")), &QAction::triggered, this,
            [this, single] { emit trackRatingChanged(single, Rating::unset); });
        for (int stars = 1; stars <= 5; ++stars) {
            connect(ratingMenu->addAction(QString(stars, QChar(u'★'))), &QAction::triggered, this,
                [this, single, stars] { emit trackRatingChanged(single, stars * 20); });
        }
    }

    menu.exec(m_resultList->viewport()->mapToGlobal(pos));
}

void SearchView::toggleFuzzyMode()
{
    m_fuzzyMode = !m_fuzzyMode;
    updateStatusLabel();
    submitQuery();
}

void SearchView::adjustRowHeight(int delta)
{
    const QFontMetrics fm(font());
    const int lineH = fm.height();
    const int minH  = lineH * 4 + 6;
    const int maxH  = lineH * 4 + 40;

    if (m_rowHeight == 0) {
        m_rowHeight = m_delegate->sizeHint(QStyleOptionViewItem{}, QModelIndex{}).height();
    }
    m_rowHeight = std::clamp(m_rowHeight + delta, minH, maxH);
    m_delegate->setRowHeight(m_rowHeight);
    // Re-layout so the new row height takes effect.
    m_resultList->doItemsLayout();
    m_resultList->viewport()->update();
}
