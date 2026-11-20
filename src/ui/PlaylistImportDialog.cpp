#include "ui/PlaylistImportDialog.h"

#include "playlist/import/YouTubeImport.h"

#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTextDocument>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <utility>

namespace {

QList<QPointer<QThread>> jobThreads;

void trackJobThread(QThread *thread)
{
    jobThreads.removeIf([](const auto &job) { return job.isNull(); });
    jobThreads.append(thread);
}

constexpr int candidatesRole = Qt::UserRole;
constexpr int resolutionRole = Qt::UserRole + 1;
constexpr int keepLabelRole = Qt::UserRole + 2;
// The result index of the row's import entry, which stays with the row however
// the preview is ordered.
constexpr int entryRole = Qt::UserRole + 3;

class CandidateDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QWidget *createEditor(QWidget *parent, const QStyleOptionViewItem &,
                          const QModelIndex &index) const override
    {
        const QStringList candidates = index.data(candidatesRole).toStringList();
        if (candidates.isEmpty()) {
            return nullptr;
        }
        auto *combo = new QComboBox(parent);
        combo->addItem(index.data(keepLabelRole).toString(), QString());
        for (const QString &path : candidates) {
            combo->addItem(path, path);
        }
        combo->addItem(QStringLiteral("(no match / clear)"), PlaylistImportDialog::noMatchMarker());
        auto *delegate = const_cast<CandidateDelegate *>(this);
        connect(combo, &QComboBox::activated, this, [delegate, combo]() {
            emit delegate->commitData(combo);
            emit delegate->closeEditor(combo);
        });
        return combo;
    }

    void setEditorData(QWidget *editor, const QModelIndex &index) const override
    {
        auto *combo = static_cast<QComboBox *>(editor);
        combo->setCurrentIndex(combo->findData(index.data(resolutionRole).toString()));
    }

    void setModelData(QWidget *editor, QAbstractItemModel *model,
                      const QModelIndex &index) const override
    {
        auto *combo = static_cast<QComboBox *>(editor);
        model->setData(index, combo->currentData(), resolutionRole);
        model->setData(index, combo->currentText(), Qt::EditRole);
    }
};

QString decisionLabel(PlaylistMatcher::Decision decision)
{
    switch (decision) {
    case PlaylistMatcher::Decision::Matched:     return QStringLiteral("matched");
    case PlaylistMatcher::Decision::Approximate: return QStringLiteral("approx");
    case PlaylistMatcher::Decision::MultiMatch:  return QStringLiteral("multi");
    case PlaylistMatcher::Decision::Pending:     return QStringLiteral("pending");
    }
    return QString();
}

QTableWidgetItem *readOnlyItem(const QString &text)
{
    auto *item = new QTableWidgetItem(text);
    item->setFlags(item->flags() & ~Qt::ItemIsEditable);
    return item;
}

} // namespace

PlaylistImportDialog::PlaylistImportDialog(const StoreFile &dbPath, const QString &playlistName,
                                           QWidget *parent)
    : QDialog(parent)
    , m_dbPath(dbPath)
{
    setWindowTitle(QStringLiteral("Import into \"%1\"").arg(playlistName));
    setModal(true);
    resize(720, 620);

    auto *layout = new QVBoxLayout(this);

    auto *hint = new QLabel(QStringLiteral(
        "Paste a tracklist (one \"Artist - Title\" per line), an m3u/m3u8, or csv, "
        "or load a file. Nothing is written until you press Add."), this);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    // YouTube / YT Music playlist fetch row (yt-dlp, no account or paid
    // middleman). Greyed out with an explanation when the tool is missing.
    auto *urlRow = new QHBoxLayout();
    m_urlBox = new QLineEdit(this);
    m_fetchButton = new QPushButton(QStringLiteral("Fetch"), this);
    const bool haveYtDlp = YouTubePlaylistFetcher::toolAvailable();
    if (haveYtDlp) {
        m_urlBox->setPlaceholderText(
            QStringLiteral("YouTube / YouTube Music playlist URL (public or unlisted)…"));
    } else {
        m_urlBox->setPlaceholderText(
            QStringLiteral("Install yt-dlp to fetch YouTube/YT Music playlists by URL"));
        m_urlBox->setEnabled(false);
        m_fetchButton->setEnabled(false);
    }
    connect(m_fetchButton, &QPushButton::clicked, this, &PlaylistImportDialog::fetchUrl);
    connect(m_urlBox, &QLineEdit::returnPressed, this, &PlaylistImportDialog::fetchUrl);
    urlRow->addWidget(m_urlBox, 1);
    urlRow->addWidget(m_fetchButton);
    layout->addLayout(urlRow);

    m_input = new QPlainTextEdit(this);
    m_input->setPlaceholderText(QStringLiteral("Miles Davis - So What\nRadiohead - Karma Police\n…"));
    layout->addWidget(m_input, 2);

    auto *buttonRow = new QHBoxLayout();
    auto *loadButton = new QPushButton(QStringLiteral("Load file…"), this);
    connect(loadButton, &QPushButton::clicked, this, &PlaylistImportDialog::loadFile);
    buttonRow->addWidget(loadButton);
    m_matchButton = new QPushButton(QStringLiteral("Match against library"), this);
    m_matchButton->setDefault(true);
    connect(m_matchButton, &QPushButton::clicked, this, &PlaylistImportDialog::runMatch);
    buttonRow->addWidget(m_matchButton);
    m_exactMatch = new QCheckBox(QStringLiteral("Exact only"), this);
    m_exactMatch->setToolTip(QStringLiteral(
        "Match by exact text only, no fuzzy/relaxed guessing. Stricter: uncertain "
        "rows stay pending instead of being approximated."));
    buttonRow->addWidget(m_exactMatch);
    m_status = new QLabel(this);
    buttonRow->addWidget(m_status, 1);
    layout->addLayout(buttonRow);

    m_preview = new QTableWidget(0, 4, this);
    m_preview->setHorizontalHeaderLabels({QStringLiteral("Status"), QStringLiteral("Title"),
                                          QStringLiteral("Artist"), QStringLiteral("Resolved to")});
    m_preview->horizontalHeader()->setStretchLastSection(true);
    m_preview->verticalHeader()->setVisible(false);
    m_preview->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_preview->setEditTriggers(QAbstractItemView::SelectedClicked
                              | QAbstractItemView::DoubleClicked
                              | QAbstractItemView::EditKeyPressed);
    m_preview->setItemDelegateForColumn(3, new CandidateDelegate(m_preview));
    layout->addWidget(m_preview, 3);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    m_addButton = buttons->button(QDialogButtonBox::Ok);
    m_addButton->setText(QStringLiteral("Add"));
    m_addButton->setEnabled(false);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_input, &QPlainTextEdit::textChanged, this, [this]() {
        ++m_inputRevision;
        m_cacheValid = false;
        m_cachedParse = {};
        if (m_settingInput) {
            return;
        }
        cancelRequest();
        clearPreview();
        m_status->setText(QStringLiteral("Edited; match again."));
    });
}

PlaylistImportDialog::~PlaylistImportDialog()
{
    cancelRequest();
    for (QThread *thread : {m_parseThread, m_workerThread}) {
        if (thread != nullptr) {
            thread->requestInterruption();
            thread->quit();
        }
    }
}

void PlaylistImportDialog::shutdownJobs(QObject *context, std::function<void()> finished)
{
    jobThreads.removeIf([](const auto &thread) { return thread.isNull(); });
    if (jobThreads.isEmpty()) {
        QTimer::singleShot(0, context, std::move(finished));
        return;
    }
    auto pending = std::make_shared<qsizetype>(jobThreads.size());
    for (const auto &thread : jobThreads) {
        QObject::connect(thread, &QObject::destroyed, context, [pending, finished] {
            if (--*pending == 0) finished();
        });
        thread->requestInterruption();
        thread->quit();
    }
}

void PlaylistImportDialog::done(int result)
{
    m_closed = true;
    cancelRequest();
    QDialog::done(result);
}

bool PlaylistImportDialog::isCurrent(quint64 generation) const
{
    return !m_closed && generation == m_generation;
}

void PlaylistImportDialog::cancelRequest()
{
    if (m_cancelled != nullptr) {
        m_cancelled->store(true, std::memory_order_relaxed);
    }
    ++m_generation;
    m_cancelled = std::make_shared<std::atomic_bool>(false);
    m_matching = false;
    m_matchButton->setEnabled(true);
}

void PlaylistImportDialog::clearPreview()
{
    m_results.clear();
    m_preview->setRowCount(0);
    m_header = {};
    m_addButton->setEnabled(false);
}

void PlaylistImportDialog::ensureParser()
{
    if (m_parser != nullptr) {
        return;
    }
    qRegisterMetaType<PlaylistImportParseResult>();
    m_parseThread = new QThread;
    trackJobThread(m_parseThread);
    m_parser = new PlaylistParseWorker;
    m_parser->moveToThread(m_parseThread);
    connect(m_parseThread, &QThread::finished, m_parser, &QObject::deleteLater);
    connect(m_parseThread, &QThread::finished, m_parseThread, &QObject::deleteLater);
    connect(m_parser, &PlaylistParseWorker::fileRead, this,
            [this](quint64 generation, const QString &text,
                   PlaylistImportParseResult result, const QString &error) {
                if (!isCurrent(generation)) {
                    return;
                }
                if (!error.isEmpty()) {
                    m_status->setText(QStringLiteral("Load failed: %1").arg(error));
                    return;
                }
                if (result.entries.isEmpty()) {
                    m_status->setText(QStringLiteral("No entries found in the file."));
                    return;
                }
                m_settingInput = true;
                m_input->setPlainText(text);
                m_settingInput = false;
                m_cachedParse = std::move(result);
                m_cachedRevision = m_inputRevision;
                m_cacheValid = true;
                m_status->setText(QStringLiteral("%1 entries loaded; press Match.")
                                      .arg(m_cachedParse.entries.size()));
            }, Qt::QueuedConnection);
    connect(m_parser, &PlaylistParseWorker::parsed, this,
            [this](quint64 generation, PlaylistImportParseResult result) {
                if (!isCurrent(generation)) {
                    return;
                }
                if (!result.error.isEmpty()) {
                    m_status->setText(result.error);
                    return;
                }
                m_cachedParse = std::move(result);
                m_cachedRevision = m_inputRevision;
                m_cacheValid = true;
                startMatching();
            }, Qt::QueuedConnection);
    m_parseThread->start();
}

void PlaylistImportDialog::parseInput()
{
    const auto *document = m_input->document();
    if (document->characterCount() - 1 > PlaylistParseWorker::maximumCharacters
        || document->blockCount() > PlaylistParseWorker::maximumLines) {
        m_status->setText(PlaylistParseWorker::limitError());
        return;
    }
    ensureParser();
    m_status->setText(QStringLiteral("Parsing playlist…"));
    const QString text = m_input->toPlainText();
    QMetaObject::invokeMethod(m_parser,
        [parser = m_parser, generation = m_generation, text, cancelled = m_cancelled]() {
            parser->parseText(generation, text, cancelled);
        }, Qt::QueuedConnection);
}

void PlaylistImportDialog::ensureWorker()
{
    if (m_worker != nullptr) {
        return;
    }
    qRegisterMetaType<QVector<PlaylistImport::ImportEntry>>();
    qRegisterMetaType<PlaylistImportMatch>();
    m_workerThread = new QThread;
    trackJobThread(m_workerThread);
    m_worker = new PlaylistImportWorker(m_dbPath);
    m_worker->moveToThread(m_workerThread);
    connect(m_worker, &PlaylistImportWorker::progress, this, &PlaylistImportDialog::onProgress,
            Qt::QueuedConnection);
    connect(m_worker, &PlaylistImportWorker::matched, this, &PlaylistImportDialog::onMatched,
            Qt::QueuedConnection);
    connect(m_worker, &PlaylistImportWorker::finished, this, &PlaylistImportDialog::onFinished,
            Qt::QueuedConnection);
    connect(m_worker, &PlaylistImportWorker::error, this, &PlaylistImportDialog::onError,
            Qt::QueuedConnection);
    connect(m_workerThread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_workerThread, &QThread::finished, m_workerThread, &QObject::deleteLater);
    m_workerThread->start();
}

void PlaylistImportDialog::loadFile()
{
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("Import playlist file"), QString(),
        QStringLiteral("Playlists (*.jsonl *.ndjson *.m3u *.m3u8 *.csv *.txt);;All files (*)"));
    if (path.isEmpty()) {
        return;
    }
    loadPath(path);
}

void PlaylistImportDialog::loadPath(const QString &path)
{
    if (m_closed || path.isEmpty()) {
        return;
    }
    cancelRequest();
    clearPreview();
    ensureParser();
    m_status->setText(QStringLiteral("Loading playlist…"));
    QMetaObject::invokeMethod(m_parser,
        [parser = m_parser, generation = m_generation, path, cancelled = m_cancelled]() {
            parser->readFile(generation, path, cancelled);
        }, Qt::QueuedConnection);
}

void PlaylistImportDialog::ensureFetcher()
{
    if (m_fetcher == nullptr) {
        m_fetcher = new YouTubePlaylistFetcher(this);
        connect(m_fetcher, &YouTubePlaylistFetcher::finished, this,
                [this](const QVector<PlaylistImport::ImportEntry> &entries, const QString &title) {
                    m_fetchButton->setEnabled(true);
                    if (!isCurrent(m_fetchGeneration)) {
                        return;
                    }
                    // Render as EXTINF lines: durations survive the normal m3u
                    // parse and the user can prune lines before matching.
                    QString text = QStringLiteral("#EXTM3U\n");
                    for (const PlaylistImport::ImportEntry &entry : entries) {
                        const QString display = entry.artist.isEmpty()
                            ? entry.title
                            : QStringLiteral("%1 - %2").arg(entry.artist, entry.title);
                        text += QStringLiteral("#EXTINF:%1,%2\n")
                                    .arg(entry.durationMs / 1000).arg(display);
                        text += QStringLiteral("https://music.youtube.com/watch?v=%1\n")
                                    .arg(entry.externalId);
                    }
                    m_input->setPlainText(text);
                    m_status->setText(QStringLiteral("Fetched %1 tracks from \"%2\"; press Match.")
                                          .arg(entries.size()).arg(title));
                });
        connect(m_fetcher, &YouTubePlaylistFetcher::progress, this, [this](int count) {
            if (isCurrent(m_fetchGeneration)) {
                m_status->setText(QStringLiteral("Fetching playlist… %1 tracks (yt-dlp)").arg(count));
            }
        });
        connect(m_fetcher, &YouTubePlaylistFetcher::error, this, [this](const QString &message) {
            m_fetchButton->setEnabled(true);
            if (isCurrent(m_fetchGeneration)) {
                m_status->setText(QStringLiteral("Fetch failed: %1").arg(message));
            }
        });
    }
}

void PlaylistImportDialog::fetchUrl()
{
    const QString url = m_urlBox->text().trimmed();
    if (m_closed || url.isEmpty() || !YouTubePlaylistFetcher::toolAvailable()) {
        return;
    }
    if (!YouTubePlaylistFetcher::looksLikePlaylistUrl(url)) {
        m_status->setText(QStringLiteral("Not a YouTube playlist URL (needs a list= parameter)."));
        return;
    }
    ensureFetcher();
    if (m_fetcher->isFetching()) {
        return;
    }
    cancelRequest();
    clearPreview();
    m_fetchGeneration = m_generation;
    m_fetchButton->setEnabled(false);
    m_status->setText(QStringLiteral("Fetching playlist… (yt-dlp)"));
    m_fetcher->fetch(url);
}

void PlaylistImportDialog::runMatch()
{
    if (m_closed) {
        return;
    }
    cancelRequest();
    clearPreview();
    m_requestedExactOnly = m_exactMatch->isChecked();
    if (m_cacheValid && m_cachedRevision == m_inputRevision) {
        startMatching();
    } else {
        parseInput();
    }
}

void PlaylistImportDialog::startMatching()
{
    if (m_cachedParse.entries.isEmpty()) {
        m_status->setText(QStringLiteral("Nothing to match."));
        return;
    }
    m_header = m_cachedParse.header;
    // One row per entry, filled in result order. Rows are sized up front because
    // each insert re-lays out every candidate picker already in the table.
    m_preview->setRowCount(static_cast<int>(m_cachedParse.entries.size()));
    ensureWorker();
    m_matching = true;
    m_matchButton->setEnabled(false);
    m_status->setText(QStringLiteral("Building index…"));
    QMetaObject::invokeMethod(m_worker,
        [worker = m_worker, generation = m_generation, entries = m_cachedParse.entries,
         exactOnly = m_requestedExactOnly, cancelled = m_cancelled]() {
            worker->matchEntries(generation, entries, exactOnly, cancelled);
        }, Qt::QueuedConnection);
}

void PlaylistImportDialog::onProgress(quint64 generation, int done, int total)
{
    if (isCurrent(generation) && m_matching) {
        m_status->setText(QStringLiteral("Matching… %1 / %2").arg(done).arg(total));
    }
}

void PlaylistImportDialog::onMatched(quint64 generation, PlaylistImportMatch result)
{
    if (!isCurrent(generation) || !m_matching) {
        return;
    }
    const int index = static_cast<int>(m_results.size());
    m_results.append(std::move(result));
    appendPreviewRow(index, m_results.last());
}

void PlaylistImportDialog::onFinished(quint64 generation)
{
    if (!isCurrent(generation) || !m_matching) {
        return;
    }
    m_matching = false;
    m_matchButton->setEnabled(true);
    updateSummary();
    m_addButton->setEnabled(!m_results.isEmpty());
    // Content sizing measures every row, so it runs once the preview is complete.
    // Running it per streamed row makes the preview cost quadratic in the match count.
    m_preview->resizeColumnToContents(0);
}

void PlaylistImportDialog::onError(quint64 generation, const QString &message)
{
    if (!isCurrent(generation) || !m_matching) {
        return;
    }
    m_matching = false;
    m_matchButton->setEnabled(true);
    // Placeholder rows for entries that never resolved are dropped.
    m_preview->setRowCount(static_cast<int>(m_results.size()));
    m_status->setText(QStringLiteral("Import error: %1").arg(message));
}

const QString &PlaylistImportDialog::noMatchMarker()
{
    static const QString marker = QStringLiteral("\x01no-match");
    return marker;
}

QHash<int, QString> PlaylistImportDialog::resolvedPaths() const
{
    QHash<int, QString> out;
    for (int row = 0; row < m_preview->rowCount(); ++row) {
        const auto *item = m_preview->item(row, 3);
        const QString path = item == nullptr ? QString() : item->data(resolutionRole).toString();
        if (!path.isEmpty()) {
            out.insert(item->data(entryRole).toInt(), path);
        }
    }
    return out;
}

void PlaylistImportDialog::appendPreviewRow(int index, const PlaylistImportMatch &match)
{
    {
        const int row = index;

        auto *statusItem = readOnlyItem(decisionLabel(match.outcome.decision));
        QString resolved;
        QString title = match.entry.title;
        QString artist = match.entry.artist;
        switch (match.outcome.decision) {
        case PlaylistMatcher::Decision::Matched:
            title = match.outcome.best.title;
            artist = match.outcome.best.artistName;
            resolved = match.outcome.best.path;
            statusItem->setForeground(QColor(0x4c, 0xaf, 0x50));
            break;
        case PlaylistMatcher::Decision::Approximate:
            title = match.outcome.best.title;
            artist = match.outcome.best.artistName;
            statusItem->setText(QStringLiteral("approx ~%1%").arg(match.outcome.confidence0To100));
            statusItem->setForeground(QColor(0xff, 0xa7, 0x26));
            break;
        case PlaylistMatcher::Decision::MultiMatch:
            statusItem->setForeground(QColor(0xff, 0xb7, 0x4d));
            break;
        case PlaylistMatcher::Decision::Pending:
            resolved = QStringLiteral("—");
            break;
        }
        m_preview->setItem(row, 0, statusItem);
        m_preview->setItem(row, 1, readOnlyItem(title));
        m_preview->setItem(row, 2, readOnlyItem(artist));

        QTableWidgetItem *item = nullptr;
        if (!match.outcome.candidatePaths.isEmpty()) {
            const QString keepLabel = QStringLiteral("(keep %1)").arg(decisionLabel(match.outcome.decision));
            item = new QTableWidgetItem(keepLabel);
            item->setData(candidatesRole, match.outcome.candidatePaths);
            item->setData(keepLabelRole, keepLabel);
            item->setToolTip(QStringLiteral("Double-click or press F2 to choose a candidate."));
        } else {
            item = readOnlyItem(resolved);
        }
        item->setData(entryRole, index);
        m_preview->setItem(row, 3, item);
    }
}

void PlaylistImportDialog::updateSummary()
{
    int matched = 0, approx = 0, multi = 0, pending = 0;
    for (const PlaylistImportMatch &match : m_results) {
        switch (match.outcome.decision) {
        case PlaylistMatcher::Decision::Matched:     ++matched; break;
        case PlaylistMatcher::Decision::Approximate: ++approx;  break;
        case PlaylistMatcher::Decision::MultiMatch:  ++multi;   break;
        case PlaylistMatcher::Decision::Pending:     ++pending; break;
        }
    }
    const QString headerNote = m_header.present && !m_header.name.isEmpty()
        ? QStringLiteral("playlist \"%1\" · ").arg(m_header.name)
        : QString();
    m_status->setText(QStringLiteral("%1%2 matched · %3 approx · %4 multi · %5 pending. Pick a "
                                     "candidate by double-clicking its cell; Add inserts all.")
                          .arg(headerNote).arg(matched).arg(approx).arg(multi).arg(pending));
}
