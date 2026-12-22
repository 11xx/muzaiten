#include "playlist/PlaylistDropImportWorker.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "playlist/PlaylistImportWorker.h"
#include "playlist/PlaylistMatchIndex.h"
#include "playlist/PlaylistParseWorker.h"
#include "native/Crypto.h"
#include <filesystem>
#include <string>
#include <utility>

namespace {

QString fileNameFromPath(const QString &path)
{
    const QByteArray bytes = path.toUtf8();
    const std::string name = std::filesystem::path(
                                 std::string(bytes.constData(), static_cast<std::size_t>(bytes.size())))
                                 .filename()
                                 .string();
    return QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size()));
}

QString completeBaseNameFromPath(const QString &path)
{
    const QString name = fileNameFromPath(path);
    const qsizetype dot = name.lastIndexOf(QLatin1Char('.'));
    return dot >= 0 ? name.left(dot) : name;
}
PlaylistItem itemFromMatch(const PlaylistImportMatch &match)
{
    PlaylistItem item;
    item.query = match.outcome.queryUsed;
    item.titleSnapshot = match.entry.title;
    item.artistSnapshot = match.entry.artist;
    item.albumSnapshot = match.entry.album;
    item.durationMs = match.entry.durationMs;
    item.comment = match.entry.comment.isEmpty() ? match.entry.rawLine : match.entry.comment;
    item.candidatePaths = match.outcome.candidatePaths;
    switch (match.outcome.decision) {
    case PlaylistMatcher::Decision::Matched:
    case PlaylistMatcher::Decision::Approximate: {
        const auto &record = match.outcome.best;
        item.trackPath = record.path;
        item.titleSnapshot = record.title;
        item.artistSnapshot = record.artistName;
        item.albumSnapshot = record.albumTitle;
        item.durationMs = record.durationMs;
        item.status = match.outcome.decision == PlaylistMatcher::Decision::Matched ? PlaylistItemStatus::Matched : PlaylistItemStatus::Approximate;
        if (item.status == PlaylistItemStatus::Matched) { item.comment = match.entry.comment; item.candidatePaths.clear(); }
        break;
    }
    case PlaylistMatcher::Decision::MultiMatch: item.status = PlaylistItemStatus::MultiMatch; break;
    case PlaylistMatcher::Decision::Pending: item.status = PlaylistItemStatus::Pending; break;
    }
    item.externalId = match.entry.externalId;
    item.addedAt = match.entry.addedAt;
    item.sourceText = match.entry.artist.isEmpty() ? match.entry.title : QStringLiteral("%1 - %2").arg(match.entry.artist,match.entry.title);
    if (item.sourceText.isEmpty()) item.sourceText = match.entry.rawLine;
    if (!match.entry.album.isEmpty() && !item.sourceText.isEmpty()) item.sourceText += QStringLiteral(" — %1").arg(match.entry.album);
    return item;
}
}

PlaylistDropImportWorker::PlaylistDropImportWorker(StoreFile dbPath, StoreFile playlistDbPath, QObject *parent)
    : QObject(parent), m_dbPath(std::move(dbPath)), m_playlistDbPath(std::move(playlistDbPath)) {}
PlaylistDropImportWorker::~PlaylistDropImportWorker() { delete m_db; delete m_playlists; }

bool PlaylistDropImportWorker::ensureIndex()
{
    if (m_indexBuilt) return true;
    if (m_stop->load(std::memory_order_relaxed)) return false;
    if (!m_db) {
        m_db = new Database(QStringLiteral("playlist-drop-import-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
        if (!m_db->openReadOnly(m_dbPath.path())) {
            const auto message = m_db->lastError(); delete m_db; m_db = nullptr;
            emit error(message); return false;
        }
    }
    auto index = PlaylistImport::buildMatchIndex(*m_db,[this] { return m_stop->load(std::memory_order_relaxed); });
    if (!index) return false;
    m_index = std::move(*index); m_indexBuilt = true;
    return true;
}
bool PlaylistDropImportWorker::ensurePlaylists()
{
    if (m_playlists) return true;
    if (m_playlistDbPath.isEmpty()) return false;
    m_playlists = new PlaylistDatabase(QStringLiteral("playlist-drop-write-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
    if (m_playlists->open(m_playlistDbPath.path())) return true;
    const auto message = m_playlists->lastError(); delete m_playlists; m_playlists = nullptr;
    emit error(message); return false;
}
void PlaylistDropImportWorker::skipPlaylist(qint64 playlistId)
{
    std::scoped_lock lock(m_skipMutex); m_skip.insert(playlistId);
}
bool PlaylistDropImportWorker::isSkipped(qint64 playlistId)
{
    std::scoped_lock lock(m_skipMutex); return m_skip.contains(playlistId);
}
bool PlaylistDropImportWorker::commitBatch(qint64 playlistId, QVector<PlaylistItem> &items)
{
    if (items.isEmpty()) return true;
    if (isSkipped(playlistId)) { items.clear(); return true; }
    auto committed = m_playlists->appendItemsWithRows(playlistId,items);
    if (committed.size() != items.size()) { emit error(m_playlists->lastError()); return false; }
    items.clear();
    emit itemsCommitted(playlistId,std::move(committed));
    return true;
}
void PlaylistDropImportWorker::runFiles(QStringList paths)
{
    if (!ensurePlaylists()) { emit finished(false); return; }
    QVector<Job> jobs;
    QSet<QString> names;
    for (const auto &playlist : m_playlists->playlists()) names.insert(playlist.name);
    for (const auto &path : paths) {
        if (m_stop->load(std::memory_order_relaxed)) { emit finished(true); return; }
        PlaylistParseWorker parser;
        PlaylistImportParseResult parsed;
        QString failure;
        connect(&parser,&PlaylistParseWorker::fileRead,&parser,[&](quint64,const QString &,PlaylistImportParseResult result,const QString &message) {
            parsed = std::move(result); failure = message;
        });
        parser.readFile(0,path,m_stop);
        if (m_stop->load(std::memory_order_relaxed)) { emit finished(true); return; }
        if (!failure.isEmpty()) { emit error(failure); continue; }
        if (parsed.entries.isEmpty()) {
            emit error(QStringLiteral("No playlist entries in %1").arg(fileNameFromPath(path)));
            continue;
        }
        QString base = parsed.header.present && !parsed.header.name.trimmed().isEmpty()
            ? parsed.header.name.trimmed()
            : completeBaseNameFromPath(path);
        if (base.isEmpty()) base = QStringLiteral("Imported playlist");
        QString name = base;
        for (int suffix = 2; names.contains(name); ++suffix) name = QStringLiteral("%1 (%2)").arg(base).arg(suffix);
        const qint64 id = m_playlists->createPlaylist(name,parsed.header.comment);
        if (id <= 0) { emit error(m_playlists->lastError()); continue; }
        names.insert(name);
        emit playlistsCreated({m_playlists->playlist(id)});
        jobs.append({id,std::move(parsed.entries)});
    }
    if (jobs.isEmpty() || !ensureIndex()) {
        emit finished(m_stop->load(std::memory_order_relaxed));
        return;
    }
    run(jobs);
}
void PlaylistDropImportWorker::run(const QVector<Job> &jobs)
{
    bool interrupted = false;
    for (const auto &job : jobs) {
        if (m_stop->load(std::memory_order_relaxed)) { interrupted = true; break; }
        QVector<PlaylistItem> batch;
        bool failed = false;
        if (!isSkipped(job.playlistId)) {
            for (const auto &entry : job.entries) {
                if (m_stop->load(std::memory_order_relaxed)) { interrupted = true; break; }
                if (isSkipped(job.playlistId)) break;
                batch.append(itemFromMatch({entry, PlaylistMatcher::match(m_index, entry)}));
                if (batch.size() >= 64 && !commitBatch(job.playlistId, batch)) {
                    failed = true;
                    break;
                }
            }
        }
        if (!failed && !commitBatch(job.playlistId, batch)) failed = true;
        emit playlistFinished(job.playlistId);
        if (interrupted || failed) break;
    }
    emit finished(interrupted);
}
