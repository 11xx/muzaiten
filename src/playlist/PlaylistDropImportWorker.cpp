#include "playlist/PlaylistDropImportWorker.h"

#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "playlist/PlaylistImportWorker.h"
#include "playlist/PlaylistMatchIndex.h"
#include "playlist/PlaylistParseWorker.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

std::string fileNameFromPath(std::string_view path)
{
    return std::filesystem::path(std::string(path)).filename().string();
}

std::string completeBaseNameFromPath(std::string_view path)
{
    const std::string name = fileNameFromPath(path);
    const std::size_t dot = name.rfind('.');
    return dot != std::string::npos ? name.substr(0, dot) : name;
}

PlaylistItem itemFromMatch(const PlaylistImportMatch &match)
{
    PlaylistItem item;
    item.query = match.outcome.queryUsed;
    item.titleSnapshot = match.entry.title;
    item.artistSnapshot = match.entry.artist;
    item.albumSnapshot = match.entry.album;
    item.durationMs = match.entry.durationMs;
    item.comment = match.entry.comment.empty() ? match.entry.rawLine : match.entry.comment;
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
        item.status = match.outcome.decision == PlaylistMatcher::Decision::Matched
            ? PlaylistItemStatus::Matched
            : PlaylistItemStatus::Approximate;
        if (item.status == PlaylistItemStatus::Matched) {
            item.comment = match.entry.comment;
            item.candidatePaths.clear();
        }
        break;
    }
    case PlaylistMatcher::Decision::MultiMatch:
        item.status = PlaylistItemStatus::MultiMatch;
        break;
    case PlaylistMatcher::Decision::Pending:
        item.status = PlaylistItemStatus::Pending;
        break;
    }
    item.externalId = match.entry.externalId;
    item.addedAt = match.entry.addedAt;
    item.sourceText = match.entry.artist.empty()
        ? match.entry.title
        : (match.entry.artist + " - " + match.entry.title);
    if (item.sourceText.empty()) {
        item.sourceText = match.entry.rawLine;
    }
    if (!match.entry.album.empty() && !item.sourceText.empty()) {
        item.sourceText += " \xE2\x80\x94 " + match.entry.album;
    }
    return item;
}

} // namespace

PlaylistDropImportWorker::PlaylistDropImportWorker(StoreFile dbPath, StoreFile playlistDbPath)
    : m_dbPath(std::move(dbPath))
    , m_playlistDbPath(std::move(playlistDbPath))
{
}

PlaylistDropImportWorker::~PlaylistDropImportWorker()
{
    delete m_db;
    delete m_playlists;
}

bool PlaylistDropImportWorker::ensureIndex()
{
    if (m_indexBuilt) {
        return true;
    }
    if (m_stop->load(std::memory_order_relaxed)) {
        return false;
    }
    if (!m_db) {
        m_db = new Database("playlist-drop-import-" + muzaiten::native::randomUuidV4());
        if (!m_db->openReadOnly(m_dbPath.path())) {
            const auto message = m_db->lastError();
            delete m_db;
            m_db = nullptr;
            error(message);
            return false;
        }
    }
    auto index = PlaylistImport::buildMatchIndex(*m_db, [this] {
        return m_stop->load(std::memory_order_relaxed);
    });
    if (!index) {
        return false;
    }
    m_index = std::move(*index);
    m_indexBuilt = true;
    return true;
}

bool PlaylistDropImportWorker::ensurePlaylists()
{
    if (m_playlists) {
        return true;
    }
    if (m_playlistDbPath.isEmpty()) {
        return false;
    }
    m_playlists = new PlaylistDatabase("playlist-drop-write-" + muzaiten::native::randomUuidV4());
    if (m_playlists->open(m_playlistDbPath.path())) {
        return true;
    }
    const auto message = m_playlists->lastError();
    delete m_playlists;
    m_playlists = nullptr;
    error(message);
    return false;
}

void PlaylistDropImportWorker::skipPlaylist(std::int64_t playlistId)
{
    std::scoped_lock lock(m_skipMutex);
    m_skip.insert(playlistId);
}

bool PlaylistDropImportWorker::isSkipped(std::int64_t playlistId)
{
    std::scoped_lock lock(m_skipMutex);
    return m_skip.contains(playlistId);
}

bool PlaylistDropImportWorker::commitBatch(std::int64_t playlistId, std::vector<PlaylistItem> &items)
{
    if (items.empty()) {
        return true;
    }
    if (isSkipped(playlistId)) {
        items.clear();
        return true;
    }
    auto committed = m_playlists->appendItemsWithRows(playlistId, items);
    if (committed.size() != items.size()) {
        error(m_playlists->lastError());
        return false;
    }
    items.clear();
    itemsCommitted(playlistId, std::move(committed));
    return true;
}

void PlaylistDropImportWorker::runFiles(std::vector<std::string> paths)
{
    if (!ensurePlaylists()) {
        finished(false);
        return;
    }
    std::vector<Job> jobs;
    std::unordered_set<std::string> names;
    for (const auto &playlist : m_playlists->playlists()) {
        names.insert(playlist.name);
    }
    for (const auto &path : paths) {
        if (m_stop->load(std::memory_order_relaxed)) {
            finished(true);
            return;
        }
        PlaylistParseWorker parser;
        PlaylistImportParseResult parsed;
        std::string failure;
        auto conn = parser.fileRead.connectScoped(
            [&](std::uint64_t, const std::string &, PlaylistImportParseResult result, const std::string &message) {
                parsed = std::move(result);
                failure = message;
            });
        parser.readFile(0, path, m_stop);
        if (m_stop->load(std::memory_order_relaxed)) {
            finished(true);
            return;
        }
        if (!failure.empty()) {
            error(failure);
            continue;
        }
        if (parsed.entries.empty()) {
            error("No playlist entries in " + fileNameFromPath(path));
            continue;
        }
        const std::string headerName = muzaiten::native::trimUnicode(parsed.header.name);
        std::string base = parsed.header.present && !headerName.empty()
            ? headerName
            : completeBaseNameFromPath(path);
        if (base.empty()) {
            base = "Imported playlist";
        }
        std::string name = base;
        for (int suffix = 2; names.contains(name); ++suffix) {
            name = base + " (" + std::to_string(suffix) + ")";
        }
        const std::int64_t id = m_playlists->createPlaylist(name, parsed.header.comment);
        if (id <= 0) {
            error(m_playlists->lastError());
            continue;
        }
        names.insert(name);
        playlistsCreated({m_playlists->playlist(id)});
        jobs.push_back({id, std::move(parsed.entries)});
    }
    if (jobs.empty() || !ensureIndex()) {
        finished(m_stop->load(std::memory_order_relaxed));
        return;
    }
    run(jobs);
}

void PlaylistDropImportWorker::run(const std::vector<Job> &jobs)
{
    bool interrupted = false;
    for (const auto &job : jobs) {
        if (m_stop->load(std::memory_order_relaxed)) {
            interrupted = true;
            break;
        }
        std::vector<PlaylistItem> batch;
        bool failed = false;
        if (!isSkipped(job.playlistId)) {
            for (const auto &entry : job.entries) {
                if (m_stop->load(std::memory_order_relaxed)) {
                    interrupted = true;
                    break;
                }
                if (isSkipped(job.playlistId)) {
                    break;
                }
                batch.push_back(itemFromMatch({entry, PlaylistMatcher::match(m_index, entry)}));
                if (batch.size() >= 64 && !commitBatch(job.playlistId, batch)) {
                    failed = true;
                    break;
                }
            }
        }
        if (!failed && !commitBatch(job.playlistId, batch)) {
            failed = true;
        }
        playlistFinished(job.playlistId);
        if (interrupted || failed) {
            break;
        }
    }
    finished(interrupted);
}
