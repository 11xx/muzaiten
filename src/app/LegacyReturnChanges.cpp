#include "app/LegacyReturnChanges.h"

#include "app/StartupStorage.h"
#include "core/Rating.h"
#include "db/Database.h"
#include "db/LegacyRating.h"
#include "domain/LegacyConstants.h"
#include "domain/PairProtocol.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "playback/PlaybackProfileJson.h"
#include "runtime/QueueSession.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "search/RankConfig.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace LegacyReturn {

namespace {

using namespace muzaiten;
using namespace muzaiten::domain;
using namespace muzaiten::domain::detail;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;
namespace nj = muzaiten::native;
using Sql = muzaiten::domain::detail::Database;

constexpr auto legacySourceKey = "org.muzaiten.legacy-source.v1";
constexpr auto recoveryQueueKey = "org.muzaiten.recovery-queue.v1";

std::int64_t integer(const Value *value, std::int64_t fallback = 0)
{
    if (const auto *number = get<std::uint64_t>(value)) return static_cast<std::int64_t>(*number);
    if (const auto *number = get<Negative>(value)) return -1 - static_cast<std::int64_t>(number->argument);
    return fallback;
}

std::string textOf(const Value *value, std::string_view key)
{
    return std::string(text(member(value, key)));
}

std::string textOf(const Value &value, std::string_view key)
{
    return textOf(&value, key);
}

std::string sqlTime(std::int64_t milliseconds)
{
    const auto seconds = milliseconds > 0 ? static_cast<std::time_t>(milliseconds / 1000) : std::time(nullptr);
    struct tm fields{};
    ::gmtime_r(&seconds, &fields);
    return std::format("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", fields.tm_year + 1900, fields.tm_mon + 1,
        fields.tm_mday, fields.tm_hour, fields.tm_min, fields.tm_sec);
}

std::int64_t nowSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// The spelling an adopted path has in Core. Older rows can hold other spellings.
std::string corePath(std::string_view value)
{
    if (!nj::isValidUtf8(value) || value.contains('\0')) return {};
    std::string path(value);
    if (path.size() >= 5 && nj::equalsIgnoreCaseAscii(std::string_view(path).substr(0, 5), "file:")) {
        if (path.size() >= 17 && nj::equalsIgnoreCaseAscii(std::string_view(path).substr(0, 17), "file://localhost/"))
            path = "file://" + path.substr(16);
        const auto decoded = nj::localPathFromFileUrl(path);
        if (!decoded) return {};
        path = *decoded;
    }
    if (!path.starts_with('/') || path.starts_with("//")) return {};
    auto cleaned = std::filesystem::path(path).lexically_normal().string();
    while (cleaned.size() > 1 && cleaned.back() == '/') cleaned.pop_back();
    return cleaned;
}

bool isServiceMedia(std::string_view path)
{
    return path.starts_with("muzaiten-ext:") || path.starts_with("ext:");
}

bool hasTable(const Sql &db, std::string_view name)
{
    return Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1", name).next();
}

std::optional<std::string_view> nullable(const std::string &value)
{
    return value.empty() ? std::nullopt : std::optional<std::string_view>(value);
}

std::string songName(std::string_view artist, std::string_view title)
{
    if (artist.empty()) return std::string(title);
    return std::string(artist) + " - " + std::string(title);
}

// One playlist or queue exactly as the upgrade brought it in.
struct AdoptedSection {
    Value header;
    std::vector<Value> occurrences;
};

struct Summary {
    std::string title, artist, albumArtist, album;
    std::int64_t durationMs = 0, size = 0, modified = 0;
};

// Reads the adopted state once, so a second pass over the updated copies can
// tell that nothing is left to do.
struct Transfer {
    const OlderStores &older;
    const NewerStores &newer;
    const std::function<bool()> &stopped;
    Changes changes;

    Transfer(const OlderStores &olderStores, const NewerStores &newerStores, const std::function<bool()> &stop)
        : older(olderStores), newer(newerStores), stopped(stop) {}

    CoreStore core = checkedResult(CoreStore::open(newer.selected.corePath()));
    HistoryStore history = checkedResult(HistoryStore::open(newer.selected));
    const Sql &coreSql = PairProtocol::sql(core);
    const Sql &historySql = PairProtocol::sql(history);
    std::string listener = checkedResult(core.installation()).listener;
    std::string sourceOrigin = nj::getString(newer.adoption, "source_origin");
    std::vector<AdoptedSection> adoptedPlaylists, adoptedQueues;
    std::unordered_map<std::string, const Value *> adoptedPlaces;
    std::unordered_map<std::string, std::int64_t> playlistRows, placeRows;

    // Every path of every recording, by the recording that speaks for its group.
    std::map<std::string, std::string, std::less<>> aliases;
    std::unordered_map<std::string, std::set<std::string>> recordingPaths;
    std::unordered_map<std::string, std::string> filePaths;
    std::unordered_map<std::string, std::string> olderSpelling;
    std::unordered_set<std::string> olderTracks;

    struct RatingChange {
        std::string path;
        std::int64_t at = 0;
        std::optional<std::int64_t> oldUser, oldEffective, rating;
    };
    std::vector<RatingChange> ratingChanges;

    void check() const
    {
        if (stopped && stopped()) fail(CoreErrorCode::Cancelled, "Going back was cancelled");
    }

    std::string canonical(std::string_view recording) const
    {
        const auto found = aliases.find(recording);
        return found == aliases.end() ? std::string(recording) : found->second;
    }

    void readAdoptedSections();
    void indexSongs(const Sql &library);
    void indexPaths(const Sql &db);
    std::set<std::string> touchedSubjects(std::string_view kind) const;
    std::string recordTitle(std::string_view id) const;
    std::string subjectName(const Sql &library, std::string_view recording) const;
    std::optional<Summary> summary(std::string_view path) const;
    std::string olderTrack(const Sql &library, const std::string &path);
    std::string bestPath(const Sql &library, std::string_view recording) const;

    void libraryChanges();
    void ratings(const Sql &library);
    void trackRating(const Sql &library, const std::string &path, std::optional<std::int64_t> score, std::int64_t at);
    std::map<std::pair<std::string, std::string>, bool> replacedFiles;
    std::optional<std::pair<std::string, ScanFileSignature>> lastCapture(std::string_view path) const;
    bool replaced(const Sql &library, const std::string &song, const std::string &path);
    std::set<std::string> namedReplaced;
    void keepReplaced(const Sql &library, const std::map<std::string, std::string> &songs, const auto &placed);
    bool tagHolds(std::string_view path, std::optional<std::int64_t> score) const;
    std::optional<std::unordered_multimap<std::string, std::string>> releaseFiles;
    struct AlbumEdit {
        std::optional<std::int64_t> score;
        std::int64_t at = 0;
        bool agreed = true;
        std::vector<std::string> releases;
    };
    using AlbumEdits = std::map<std::pair<std::string, std::string>, AlbumEdit>; // By album artist and title.
    void albumRating(const Sql &library, const std::string &release, std::optional<std::int64_t> score, std::int64_t at,
        AlbumEdits &edits);
    void writeAlbumRatings(const Sql &library, const AlbumEdits &edits);
    void flags(const Sql &library);
    void loves(const Sql &library);
    void newerOnly(const Sql &library);
    void pins(const Sql &library);
    void genres(const Sql &library);
    void librarySettings(const Sql &library);
    std::string combined(const std::string &key, std::string_view held, const std::string &value);

    struct Row {
        std::string path, title, artist, album, comment, query, status, candidates, externalId, sourceText;
        std::int64_t durationMs = 0, addedAt = 0, modifiedAt = 0;
        bool reviewed = false, annotated = false;
    };
    Row project(const Sql &library, const PlaylistEditorRow &source);
    void playlists(const Sql &library);

    struct QueueTrack {
        std::string occurrence;
        Track track;
    };
    struct QueueCopy {
        std::string id, role;
        Json body = Json::object();
        std::vector<QueueTrack> tracks;
    };
    // Places a session added for a while, which a playlist leaves out when it saves the queue.
    struct Detours {
        std::set<std::string> temporary, generated;
        Json provenance = Json::object();
        std::string run, via;
    };
    Detours olderDetours, detours;
    void readDetours(const Json &body, const char *temporary, const std::function<std::string(const std::string &)> &named,
        Detours &into) const;
    void readOlderDetours();
    std::optional<QueueCopy> currentQueue;
    std::vector<QueueCopy> newQueues;
    std::set<std::string> activeQueues, writtenQueues;
    void planQueues(const Sql &library);
    QueueCopy planQueue(const Sql &library, const CoreQueueDocument &document);
    Json queueTracks(const QueueCopy &queue, bool occurrences) const;
    void stateChanges();
    void writeQueues(const Sql &state);

    bool eventsWritten = false;
    std::int64_t olderPlays = 0, olderRemovals = 0, olderPicks = 0;
    void historyChanges();
    std::unordered_map<std::string, std::int64_t> listenRows; // By newer id, adopted or written here.
    std::set<std::string> unplacedListens;
    void listens(ListenHistoryStore &store);
    std::vector<std::pair<std::string, ListenHistoryStore::ImportedListen>> imported; // With their recording.
    std::unordered_map<std::string, std::int64_t> forgotten; // The last moment, by path and by recording.
    void importedListens(ListenHistoryStore &store);
    void countBaselines(ListenHistoryStore &store);
    void events(ListenHistoryStore &store);
    std::set<std::pair<RowId, std::string>> ownDeliveries;
    void deliveries();

    void read();
    Changes apply();
    std::string spelling(std::string_view path) const
    {
        const auto found = olderSpelling.find(std::string(path));
        return found == olderSpelling.end() ? std::string(path) : found->second;
    }
};

void Transfer::readAdoptedSections()
{
    const auto adopted = checkedResult(CoreStore::open(newer.adopted.corePath()));
    const auto digest = valueDigest(stringValue(
        nj::getString(nj::getObjectOrEmpty(newer.adoption, "input"), "source_digest")));
    Query rows(PairProtocol::sql(adopted), R"(SELECT kind,body FROM ops_portable_inert
        WHERE digest=?1 AND carrier=?2 AND kind IN ('section','occurrence') ORDER BY seq)",
        ByteView(digest), RowId(Carrier::Mlb));
    std::vector<AdoptedSection> *target = nullptr;
    while (rows.next()) {
        check();
        auto body = decodeRecord(rows.bytes(1));
        if (rows.text(0) == "section") {
            target = textMember(body, "kind") == "playlist" ? &adoptedPlaylists : &adoptedQueues;
            target->push_back({std::move(body), {}});
        } else if (target) {
            target->back().occurrences.push_back(std::move(body));
        }
    }
}

void Transfer::indexSongs(const Sql &library)
{
    aliases = checkedResult(core.allRecordingAliases(stopped));
    const auto spell = [&](std::string_view raw) {
        auto path = corePath(raw);
        if (!path.empty()) olderSpelling.try_emplace(path, raw);
        return path;
    };
    Query tracks(library, "SELECT path FROM tracks ORDER BY id");
    while (tracks.next()) {
        if (auto path = spell(tracks.text(0)); !path.empty()) olderTracks.insert(std::move(path));
    }
    for (const auto *sql : {"SELECT track_path FROM user_track_ratings", "SELECT track_path FROM user_track_flags"}) {
        Query rows(library, sql);
        while (rows.next()) (void)spell(rows.text(0));
    }

    for (const auto &path : newer.others) {
        const auto other = CoreStore::open(path.corePath());
        if (other) indexPaths(PairProtocol::sql(*other));
        else nj::logWarn("Skipped the file paths of an earlier library: " + other.error().detail);
    }
    indexPaths(coreSql);
}

// Adds the file paths one generation knows. The selected one comes last, so its
// word about a file counts.
void Transfer::indexPaths(const Sql &db)
{
    const auto add = [&](std::string_view recording, const std::string &path) {
        if (!recording.empty() && !path.empty()) recordingPaths[canonical(recording)].insert(path);
    };
    // The upgrade recorded the path of every song it brought in.
    Query adoptedRows(db, R"(SELECT s.public_id,r.body FROM evidence e JOIN record r ON r.rid=e.rid
        JOIN identity s ON s.rid=e.subject_rid
        WHERE e.kind IN ('org.muzaiten.library-row/1','org.muzaiten.legacy-rating-snapshot/1'))");
    while (adoptedRows.next()) {
        check();
        const auto body = decodeRecord(adoptedRows.bytes(1));
        const auto *value = member(body, "value");
        const auto *columns = member(value, "columns");
        add(adoptedRows.text(0), textOf(columns ? columns : value, "path"));
    }
    Query locators(db, "SELECT i.public_id,l.native_path FROM ops_file_locator l JOIN identity i ON i.rid=l.file_rid");
    while (locators.next()) filePaths.insert_or_assign(std::string(locators.text(0)), std::string(locators.text(1)));
    Query placements(db, R"(SELECT i.public_id,root.absolute_path,p.relative_path FROM ops_file_placement p
        JOIN ops_file_root root ON root.root=p.root JOIN identity i ON i.rid=p.file_rid)");
    while (placements.next()) {
        auto path = std::string(placements.text(1));
        if (!path.ends_with('/')) path += '/';
        path += placements.text(2);
        filePaths.insert_or_assign(std::string(placements.text(0)), std::move(path));
    }
    Query unmanaged(db, "SELECT i.public_id,a.native_path,a.recording FROM ops_adhoc_file a JOIN identity i ON i.rid=a.file_rid");
    while (unmanaged.next()) {
        filePaths.insert_or_assign(std::string(unmanaged.text(0)), std::string(unmanaged.text(1)));
        add(unmanaged.text(2), std::string(unmanaged.text(1)));
    }
    const auto bind = [&](std::string_view file, std::string_view recording) {
        if (const auto path = filePaths.find(std::string(file)); path != filePaths.end()) add(recording, path->second);
    };
    Query captures(db, "SELECT i.public_id,c.recording FROM ops_file_capture c JOIN identity i ON i.rid=c.file_rid");
    while (captures.next()) bind(captures.text(0), captures.text(1));
    Query links(db, R"(SELECT f.public_id,t.public_id FROM link_key k JOIN identity f ON f.rid=k.from_rid
        JOIN identity t ON t.rid=k.to_rid WHERE k.relation='file-of' AND k.state=?1)", RowId(LinkState::Accepted));
    while (links.next()) {
        check();
        if (links.text(1).starts_with("recording_")) bind(links.text(0), links.text(1));
    }
}

// Subjects whose standing annotation came from anywhere but the upgrade.
std::set<std::string> Transfer::touchedSubjects(std::string_view kind) const
{
    std::set<std::string> subjects;
    Query rows(coreSql, R"(SELECT DISTINCT s.public_id FROM annotation_key k
        JOIN annotation_head h ON h.k=k.k JOIN annotation a ON a.rid=h.rid
        JOIN identity o ON o.rid=a.origin_rid JOIN identity s ON s.rid=k.subject_rid
        WHERE k.kind=?1 AND o.public_id<>?2)", kind, sourceOrigin);
    while (rows.next()) subjects.emplace(rows.text(0));
    return subjects;
}

std::string Transfer::recordTitle(std::string_view id) const
{
    const auto held = checkedResult(core.find(id));
    if (!held || held->body.empty()) return {};
    return textOf(decodeRecord(held->body), "title");
}

std::string Transfer::subjectName(const Sql &library, std::string_view recording) const
{
    if (const auto paths = recordingPaths.find(canonical(recording)); paths != recordingPaths.end()) {
        for (const auto &path : paths->second) {
            Query row(library, "SELECT artist_name,title,filename FROM tracks WHERE path=?1", spelling(path));
            if (row.next()) return songName(row.text(0), row.text(1).empty() ? row.text(2) : row.text(1));
            if (const auto found = summary(path); found && !found->title.empty())
                return songName(found->artist, found->title);
        }
    }
    auto title = recordTitle(recording);
    return title.empty() ? std::string(recording) : title;
}

std::optional<Summary> Transfer::summary(std::string_view path) const
{
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        Query row(coreSql, R"(SELECT p.byte_size,p.mtime_seconds,s.title,s.artist_name,s.album_artist_name,
            s.album_title,s.duration_ms FROM ops_file_root root JOIN ops_file_placement p ON p.root=root.root
            LEFT JOIN ops_file_summary s ON s.file_rid=p.file_rid
            WHERE root.absolute_path=?1 AND p.relative_path=?2)", path.substr(0, slash ? slash : 1), path.substr(slash + 1));
        if (!row.next()) continue;
        return Summary{std::string(row.text(2)), std::string(row.text(3)), std::string(row.text(4)),
            std::string(row.text(5)), row.integer(6), row.integer(0), row.integer(1)};
    }
    return {};
}

// Returns the older spelling of a path. A song found since the upgrade gets the
// row an older scan starts with, and that scan reads the rest from the file.
std::string Transfer::olderTrack(const Sql &library, const std::string &path)
{
    if (olderTracks.contains(path)) return spelling(path);
    const auto raw = spelling(path);
    const std::filesystem::path file(raw);
    const auto known = summary(path).value_or(Summary{});
    const auto name = file.filename().string();
    write(library, R"(INSERT INTO tracks(path,parent_dir,filename,title,artist_name,album_artist_name,album_title,
        duration_ms,file_size,file_mtime,scanned_at,metadata_scanned)
        VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,datetime('now'),0) ON CONFLICT(path) DO NOTHING)",
        raw, file.parent_path().string(), name, known.title.empty() ? file.stem().string() : known.title,
        nullable(known.artist), nullable(known.albumArtist), nullable(known.album),
        known.durationMs > 0 ? std::optional(RowId(known.durationMs)) : std::nullopt,
        RowId(known.size), RowId(known.modified));
    olderTracks.insert(path);
    olderSpelling.try_emplace(path, raw);
    changes.carry("songs");
    return raw;
}

std::string Transfer::bestPath(const Sql &library, std::string_view recording) const
{
    const auto paths = recordingPaths.find(canonical(recording));
    if (paths == recordingPaths.end()) return {};
    std::string fallback;
    for (const auto &path : paths->second) {
        if (!olderTracks.contains(path)) continue;
        Query present(library, "SELECT 1 FROM tracks WHERE path=?1 AND missing=0", spelling(path));
        if (present.next()) return path;
        if (fallback.empty()) fallback = path;
    }
    for (const auto &path : paths->second)
        if (summary(path)) return path;
    return fallback.empty() ? *paths->second.begin() : fallback;
}

// The recording Core last read at a path, even when a scan has missed the file since.
std::optional<std::pair<std::string, ScanFileSignature>> Transfer::lastCapture(std::string_view path) const
{
    // A carried capture repeats the whole seconds of the older library.
    Query row(coreSql, R"(SELECT c.recording,c.byte_size,c.mtime_seconds,CASE WHEN c.observed_at<>?2 THEN c.mtime_nanoseconds END
        FROM ops_file_root root
        JOIN ops_file_placement p ON p.root=root.root AND p.relative_path=substr(?1,length(rtrim(root.absolute_path,'/'))+2)
        JOIN ops_file_capture c ON c.file_rid=p.file_rid
        WHERE substr(?1,1,length(rtrim(root.absolute_path,'/'))+1)=rtrim(root.absolute_path,'/')||'/'
        ORDER BY p.present DESC,c.observed_at DESC LIMIT 1)", path, RowId(carriedCapture));
    if (!row.next()) return {};
    return std::pair(std::string(row.text(0)),
        ScanFileSignature{row.integer(1), row.integer(2),
            row.null(3) ? std::nullopt : std::optional(static_cast<int>(row.integer(3)))});
}

// Whether another file than the edited song's stands at the path. The older
// player goes by the path alone and would show the edit on the wrong song.
bool Transfer::replaced(const Sql &library, const std::string &song, const std::string &path)
{
    const auto [held, added] = replacedFiles.try_emplace({song, path}, false);
    const auto live = added ? AnalysisSource::observe(path) : std::nullopt;
    if (!live) return held->second;
    const auto stamp = [](const ScanFileSignature &file) { return std::pair(file.size, file.mtimeSeconds); };
    Query row(library, "SELECT file_size,file_mtime FROM tracks WHERE path=?1 AND file_size>0", spelling(path));
    std::optional<std::pair<std::int64_t, std::int64_t>> recorded;
    if (row.next()) recorded = {row.integer(0), row.integer(1)};
    auto last = lastCapture(path);
    if (const auto current = core.ratingSelection(path); current && *current && (*current)->selectedSource)
        last = {(*current)->recording, (*current)->selectedSource->signature};
    if (last && (canonical(last->first) == song || recorded == stamp(last->second)))
        // Core reads a file again as it writes a rating into it, so its own change never counts.
        held->second = !scanSignatureMatchesRecord(last->second, live->signature);
    else
        held->second = recorded && *recorded != stamp(live->signature);
    return held->second;
}

// Lists the songs whose edit found another file, unless the path has an edit of its present song.
void Transfer::keepReplaced(const Sql &library, const std::map<std::string, std::string> &songs, const auto &placed)
{
    for (const auto &[path, song] : songs)
        if (!placed.contains(path) && namedReplaced.insert(path).second)
            changes.keep("replaced_files", subjectName(library, song));
}

// Whether the file already carries the rating, so no write is left to do.
bool Transfer::tagHolds(std::string_view path, std::optional<std::int64_t> score) const
{
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        Query file(coreSql, R"(SELECT p.file_rid,s.file_rating FROM ops_file_root root
            JOIN ops_file_placement p ON p.root=root.root LEFT JOIN ops_file_summary s ON s.file_rid=p.file_rid
            WHERE root.absolute_path=?1 AND p.relative_path=?2)", path.substr(0, slash ? slash : 1), path.substr(slash + 1));
        if (!file.next()) continue;
        if (!file.null(1) && file.integer(1) == score.value_or(-1)) return true;
        Query intent(coreSql, R"(SELECT i.disposition,a.score FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
            WHERE i.file_rid=?1 ORDER BY i.intent DESC LIMIT 1)", file.integer(0));
        if (!intent.next()) return false;
        const auto state = static_cast<RatingIntentState>(intent.integer(0));
        const bool same = score ? !intent.null(1) && intent.integer(1) == *score : intent.null(1);
        return same && (state == RatingIntentState::Published || state == RatingIntentState::Matching);
    }
    return false;
}

void Transfer::trackRating(const Sql &library, const std::string &path, std::optional<std::int64_t> score,
    std::int64_t at)
{
    RatingChange change{path, at, {}, {}, score};
    bool scanned = false, queued = false;
    const auto held = spelling(path);
    {
        Query row(library, R"(SELECT u.rating_0_100,t.rating_0_100,p.status FROM (SELECT ?1 AS path) k
            LEFT JOIN tracks t ON t.path=k.path LEFT JOIN user_track_ratings u ON u.track_path=k.path
            LEFT JOIN pending_track_rating_writes p ON p.track_path=k.path)", held);
        row.next();
        if (!row.null(0)) change.oldUser = row.integer(0);
        scanned = !row.null(1);
        queued = !row.null(2);
        const auto effective = LegacyRating::effective(scanned ? static_cast<int>(row.integer(1)) : Rating::unset,
            change.oldUser.has_value(), static_cast<int>(change.oldUser.value_or(Rating::unset)), row.text(2));
        if (effective >= 0) change.oldEffective = effective;
    }
    const auto when = sqlTime(at);
    if (!score) {
        if (!change.oldUser && !scanned && !queued) return;
        write(library, "DELETE FROM user_track_ratings WHERE track_path=?1", held);
        write(library, "DELETE FROM pending_track_rating_writes WHERE track_path=?1", held);
        write(library, "UPDATE tracks SET rating_0_100=NULL,rating_source='none' WHERE path=?1", held);
    } else {
        // The older player shows and writes tenths of the scale.
        const RowId shown = Rating::normalized0To100(static_cast<int>(*score));
        if (change.oldUser == score && change.oldEffective && (*change.oldEffective == *score || *change.oldEffective == shown))
            return;
        const auto raw = olderTrack(library, path);
        write(library, R"(INSERT INTO user_track_ratings(track_path,rating_0_100,updated_at) VALUES(?1,?2,?3)
            ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100,updated_at=excluded.updated_at)",
            raw, RowId(*score), when);
        if (tagHolds(path, score)) {
            write(library, "DELETE FROM pending_track_rating_writes WHERE track_path=?1", raw);
            write(library, "UPDATE tracks SET rating_0_100=?2 WHERE path=?1", raw, shown);
        } else {
            write(library, R"(INSERT INTO pending_track_rating_writes(track_path,rating_0_100,status,updated_at)
                VALUES(?1,?2,'pending',?3) ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100,
                status=excluded.status,last_error=NULL,updated_at=excluded.updated_at)", raw, shown, when);
        }
    }
    ratingChanges.push_back(std::move(change));
    changes.carry("ratings");
}

void Transfer::albumRating(const Sql &library, const std::string &release, std::optional<std::int64_t> score,
    std::int64_t at, AlbumEdits &edits)
{
    if (!releaseFiles) {
        releaseFiles.emplace();
        Query files(coreSql, R"(SELECT r.public_id,f.public_id FROM ops_file_capture c JOIN identity t ON t.public_id=c.track
            JOIN track k ON k.track_rid=t.rid JOIN identity r ON r.rid=k.release_rid JOIN identity f ON f.rid=c.file_rid)");
        while (files.next()) releaseFiles->emplace(files.text(0), files.text(1));
    }
    std::set<std::pair<std::string, std::string>> albums;
    const auto [first, last] = releaseFiles->equal_range(release);
    for (const auto &[id, file] : std::ranges::subrange(first, last)) {
        const auto path = filePaths.find(file);
        if (path == filePaths.end()) continue;
        Query row(library, "SELECT album_artist_name,album_title FROM tracks WHERE path=?1", spelling(path->second));
        if (row.next() && !row.text(0).empty() && !row.text(1).empty())
            albums.emplace(row.text(0), row.text(1));
        else if (const auto known = summary(path->second); known && !known->albumArtist.empty() && !known->album.empty())
            albums.emplace(known->albumArtist, known->album);
    }
    if (albums.empty()) {
        changes.keep("album_ratings", recordTitle(release));
        return;
    }
    for (const auto &album : albums) {
        auto &edit = edits.try_emplace(album, AlbumEdit{.score = score}).first->second;
        edit.agreed &= edit.score == score;
        edit.at = std::max(edit.at, at);
        edit.releases.push_back(release);
    }
}

// Several releases can be one album to the older player. Where their ratings
// differ, none of them speaks for it and the older one stays.
void Transfer::writeAlbumRatings(const Sql &library, const AlbumEdits &edits)
{
    for (const auto &[album, edit] : edits) {
        if (!edit.agreed) {
            for (const auto &release : edit.releases) changes.keep("album_ratings", recordTitle(release));
            continue;
        }
        const auto &[artist, title] = album;
        const auto &score = edit.score;
        Query row(library, "SELECT rating_0_100 FROM user_album_ratings WHERE album_artist_name=?1 AND album_title=?2",
            artist, title);
        const bool held = row.next();
        if (score ? held && !row.null(0) && row.integer(0) == *score : !held) continue;
        if (score)
            write(library, R"(INSERT INTO user_album_ratings VALUES(?1,?2,?3,?4)
                ON CONFLICT(album_artist_name,album_title) DO UPDATE SET rating_0_100=excluded.rating_0_100,
                updated_at=excluded.updated_at)", artist, title, RowId(*score), sqlTime(edit.at));
        else
            write(library, "DELETE FROM user_album_ratings WHERE album_artist_name=?1 AND album_title=?2", artist, title);
        changes.carry("album_ratings");
    }
}

void Transfer::ratings(const Sql &library)
{
    std::set<std::string> grouped;
    for (const auto &subject : touchedSubjects("rating/1")) grouped.insert(canonical(subject));
    const std::vector<std::string> subjects(grouped.begin(), grouped.end());
    const auto active = checkedResult(core.activeRatings(listener, subjects, {}, {{}, stopped}));
    // A scan can give a file a recording of its own beside the one it came in with. The latest rating of either counts.
    std::map<std::string, std::pair<std::int64_t, std::optional<std::int64_t>>> latest;
    std::map<std::string, std::string> behind;
    AlbumEdits albums;
    for (std::size_t i = 0; i < subjects.size(); ++i) {
        check();
        const auto &subject = subjects[i];
        std::optional<std::int64_t> score;
        if (active[i].state == PersonalState::Set && active[i].score) score = static_cast<std::int64_t>(*active[i].score);
        else if (active[i].state != PersonalState::Cleared && active[i].state != PersonalState::Erased) continue;
        std::int64_t at = 0;
        if (active[i].revision)
            if (const auto revision = checkedResult(core.find(*active[i].revision)))
                at = integer(member(decodeRecord(revision->body), "at"));
        if (subject.starts_with("release_")) {
            albumRating(library, subject, score, at, albums);
            continue;
        }
        const auto paths = recordingPaths.find(subject);
        if (paths == recordingPaths.end()) {
            if (score) changes.keep("ratings_without_a_file", subjectName(library, subject));
            continue;
        }
        for (const auto &path : paths->second) {
            if (replaced(library, subject, path)) {
                behind.emplace(path, subject);
                continue;
            }
            const auto [held, added] = latest.try_emplace(path, at, score);
            if (!added && held->second.first < at) held->second = {at, score};
        }
    }
    keepReplaced(library, behind, latest);
    for (const auto &[path, rating] : latest) trackRating(library, path, rating.second, rating.first);
    writeAlbumRatings(library, albums);
}

void Transfer::flags(const Sql &library)
{
    const auto active = checkedResult(core.allActiveRadioFlags(listener, {{}, stopped}));
    const auto apply = [&](std::string_view kind, const std::string &column, const auto &on) {
        std::map<std::string, bool> groups, choices;
        std::map<std::string, std::string> behind;
        for (const auto &subject : touchedSubjects(kind)) {
            const auto group = canonical(subject);
            groups[group] |= on.contains(subject) || on.contains(group);
        }
        for (const auto &[group, set] : groups) {
            const auto paths = recordingPaths.find(group);
            if (paths == recordingPaths.end()) {
                if (set) changes.keep("radio_choices", subjectName(library, group));
                continue;
            }
            for (const auto &path : paths->second) {
                if (replaced(library, group, path)) behind.emplace(path, group);
                else choices[path] |= set;
            }
        }
        keepReplaced(library, behind, choices);
        for (const auto &[path, set] : choices) {
            Query row(library, "SELECT " + column + " FROM user_track_flags WHERE track_path=?1", spelling(path));
            if ((row.next() && row.integer(0) != 0) == set) continue;
            write(library, "INSERT INTO user_track_flags(track_path," + column + ",updated_at) VALUES(?1,?2,datetime('now'))"
                " ON CONFLICT(track_path) DO UPDATE SET " + column + "=excluded." + column + ",updated_at=excluded.updated_at",
                olderTrack(library, path), RowId(set));
            changes.carry("radio_choices");
        }
    };
    apply("org.muzaiten.never-radio/1", "never_radio", active.neverRadio);
    apply("org.muzaiten.no-learn/1", "no_learn", active.noLearn);
}

void Transfer::loves(const Sql &library)
{
    const auto touched = touchedSubjects("preference/1");
    const std::vector<std::string> subjects(touched.begin(), touched.end());
    const auto active = checkedResult(core.activePreferences(listener, subjects, {{}, stopped}));
    std::set<std::string> seen;
    for (std::size_t i = 0; i < subjects.size(); ++i) {
        if (active[i].state != PersonalState::Set || !seen.insert(canonical(subjects[i])).second) continue;
        changes.keep(active[i].value == Preference::Dislike ? "dislikes" : "loves", subjectName(library, subjects[i]));
    }
}

// Decisions and sign-ins the older player has no place for.
void Transfer::newerOnly(const Sql &library)
{
    Query matches(coreSql, R"(SELECT DISTINCT k.k,i.public_id FROM link_key k JOIN link_head h ON h.k=k.k
        JOIN link l ON l.rid=h.rid JOIN identity o ON o.rid=l.origin_rid JOIN identity i ON i.rid=k.from_rid
        WHERE k.relation='same-as' AND o.public_id<>?1 ORDER BY k.k)", sourceOrigin);
    while (matches.next())
        if (matches.text(1).starts_with("recording_")) changes.keep("song_matches", subjectName(library, matches.text(1)));

    const auto profiles = [](const std::string &path) {
        std::map<std::string, Json> found;
        const auto raw = path.empty() ? std::string() : nj::readFileText(path, 16 * 1024 * 1024).value_or(std::string());
        for (const auto &row : nj::getArrayOrEmpty(nj::parseJsonObject(raw).value_or(Json::object()), "profiles"))
            found.emplace(nj::getString(row, "name"), row);
        return found;
    };
    const auto held = profiles(older.radioProfiles);
    for (const auto &[name, row] : profiles(newer.radioProfiles)) {
        const auto same = held.find(name);
        const bool edited = name != "Default" || nj::getString(row, "createdAtUtc") != nj::getString(row, "modifiedAtUtc");
        if (same == held.end() ? edited : same->second != row) changes.keep("radio_profiles", name);
    }

    const auto connected = [](const std::string &path) {
        std::set<std::string> services;
        if (path.empty()) return services;
        const Sql db(path, false);
        if (!hasTable(db, "connections")) return services;
        Query rows(db, "SELECT extension_id FROM connections WHERE retired=0");
        while (rows.next()) services.emplace(rows.text(0));
        return services;
    };
    const auto former = connected(older.extensions);
    for (const auto &service : connected(newer.extensions))
        if (!former.contains(service)) changes.keep("service_connections", service);
}

void Transfer::pins(const Sql &library)
{
    const auto active = checkedResult(core.allActiveRadioFlags(listener, {{}, stopped})).contentPin;
    std::vector<std::string> added;
    std::set<std::string> removed;
    for (const auto &file : touchedSubjects("org.muzaiten.content-pin/1")) {
        const auto path = filePaths.find(file);
        if (path == filePaths.end()) continue;
        const bool held = Query(library, "SELECT 1 FROM content_group_pins WHERE pinned_path=?1", spelling(path->second)).next();
        if (active.contains(file) && !held) added.push_back(path->second);
        if (!active.contains(file) && held) removed.insert(path->second);
    }
    std::unordered_map<std::string, std::int64_t> groups;
    if (!added.empty()) {
        std::vector<std::string> paths(added.begin(), added.end());
        paths.insert(paths.end(), removed.begin(), removed.end());
        groups = FeatureStore(newer.features).contentGroupsForPaths(paths);
    }
    // The older pin belongs to a group of the audio index, so only a pin that
    // moved within its group has a place there.
    bool certain = true;
    for (const auto &path : added) {
        const auto group = groups.find(path);
        const auto former = std::ranges::find_if(removed, [&](const auto &candidate) {
            const auto other = groups.find(candidate);
            return group != groups.end() && other != groups.end() && other->second == group->second
                && Query(library, "SELECT 1 FROM content_group_pins WHERE content_group_id=?1 AND pinned_path=?2",
                    RowId(group->second), spelling(candidate)).next();
        });
        if (former == removed.end()) {
            certain = false;
            changes.keep("preferred_copies", path);
            continue;
        }
        const auto last = lastCapture(path);
        if (const auto song = last ? canonical(last->first) : std::string(); replaced(library, song, path)) {
            certain = false;
            keepReplaced(library, {{path, song}}, std::set<std::string>());
            continue;
        }
        write(library, "UPDATE content_group_pins SET pinned_path=?2,updated_at=datetime('now') WHERE content_group_id=?1",
            RowId(group->second), olderTrack(library, path));
        changes.carry("preferred_copies");
        removed.erase(former);
    }
    for (const auto &path : removed) {
        // It can be the former choice of a copy that found no place.
        if (!certain) {
            changes.keep("preferred_copies", path);
            continue;
        }
        write(library, "DELETE FROM content_group_pins WHERE pinned_path=?1", spelling(path));
        changes.carry("preferred_copies");
    }
}

void Transfer::genres(const Sql &library)
{
    const auto current = checkedResult(core.genreSettings());
    std::map<std::string, std::string> aliasesHeld;
    std::set<std::string> ignoredHeld;
    {
        Query rows(library, "SELECT alias_folded,canonical_folded FROM genre_aliases");
        while (rows.next()) aliasesHeld.emplace(rows.text(0), rows.text(1));
        Query skips(library, "SELECT genre_folded FROM radio_ignored_genres");
        while (skips.next()) ignoredHeld.emplace(skips.text(0));
    }
    for (const auto &[alias, target] : current.aliases) {
        if (const auto held = aliasesHeld.find(alias); held != aliasesHeld.end() && held->second == target) continue;
        write(library, R"(INSERT INTO genre_aliases VALUES(?1,?2,datetime('now')) ON CONFLICT(alias_folded)
            DO UPDATE SET canonical_folded=excluded.canonical_folded,updated_at=excluded.updated_at)", alias, target);
        changes.carry("genre_rules");
    }
    for (const auto &[alias, target] : aliasesHeld) {
        if (current.aliases.contains(alias) || !older.genreAliases.contains(alias)) continue;
        write(library, "DELETE FROM genre_aliases WHERE alias_folded=?1", alias);
        changes.carry("genre_rules");
    }
    for (const auto &genre : current.ignored) {
        if (ignoredHeld.contains(genre)) continue;
        write(library, "INSERT INTO radio_ignored_genres VALUES(?1,datetime('now'))", genre);
        changes.carry("genre_rules");
    }
    for (const auto &genre : ignoredHeld) {
        if (current.ignored.contains(genre)) continue;
        write(library, "DELETE FROM radio_ignored_genres WHERE genre_folded=?1", genre);
        changes.carry("genre_rules");
    }
}

// Several choices share one stored text, and saving one of them stores the
// defaults of all others. A field at its default says nothing about the older
// value, and a missing exclusion does not either, so both stay and are listed.
std::string Transfer::combined(const std::string &key, std::string_view held, const std::string &value)
{
    const auto was = nj::parseJson(held), is = nj::parseJson(value);
    if (!was || !is) return value;
    const auto together = [&](const Json &former, const Json &current, const std::string &name, const auto &same) {
        const auto within = [&](const Json &rows, const Json &row) {
            return std::ranges::any_of(rows, [&](const Json &other) { return same(other) == same(row); });
        };
        Json all = former;
        for (const auto &row : current)
            if (!within(all, row)) all.push_back(row);
        if (!std::ranges::all_of(former, [&](const Json &row) { return within(current, row); }))
            changes.keep("settings_at_their_default", name);
        return all;
    };
    if (key == "taste.exclusions" && was->is_array() && is->is_array()) {
        // The way their editor tells two exclusions apart.
        const auto all = together(*was, *is, key, [](const Json &row) {
            return std::pair(nj::toLowerAscii(nj::trimUnicode(nj::getString(row, "kind"))),
                nj::caseFold(nj::trimUnicode(nj::getString(row, "value"))));
        });
        return all == *was ? std::string(held) : nj::dumpJson(all);
    }
    if (!was->is_object() || !is->is_object()) return value;
    const auto defaults = nj::parseJsonObject(key == "playback.profile" ? playbackProfileToJson({})
        : key == "search.ranking" ? Search::RankConfig::defaultConfig().toJsonString()
        : key == "playback.resumeSettings" ? R"({"savePosition":true,"restorePlaybackState":true})" : "{}").value_or(Json::object());
    Json merged = *was;
    for (auto field = is->begin(); field != is->end(); ++field) {
        const auto *former = nj::findField(*was, field.key());
        if (former && *former == field.value()) continue;
        if (former && field.key() == "excludes" && former->is_array() && field.value().is_array()) {
            merged[field.key()] = together(*former, field.value(), key + " " + field.key(), std::identity());
        } else if (const auto *preset = nj::findField(defaults, field.key()); preset && *preset == field.value()) {
            if (former) changes.keep("settings_at_their_default", key + " " + field.key());
        } else {
            merged[field.key()] = field.value();
        }
    }
    return merged == *was ? std::string(held) : nj::dumpJson(merged);
}

void Transfer::librarySettings(const Sql &library)
{
    const Sql runtime(newer.runtimeLibrary, false);
    const auto reader = [](const Sql &db) {
        return [&db](const std::string &key) {
            Query row(db, "SELECT value FROM app_settings WHERE key=?1", key);
            return row.next() ? std::string(row.text(0)) : std::string();
        };
    };
    const auto save = [&](std::string_view key, std::string_view value) {
        write(library, R"(INSERT INTO app_settings VALUES(?1,?2,datetime('now')) ON CONFLICT(key)
            DO UPDATE SET value=excluded.value,updated_at=excluded.updated_at)", key, value);
        changes.carry("settings");
    };
    // The upgrade writes every scrobbling destination, so compare what they mean.
    const bool sameDestinations = ScrobbleDestinationConfig::toJson(ScrobbleDestinationConfig::load(reader(library)))
        == ScrobbleDestinationConfig::toJson(ScrobbleDestinationConfig::load(reader(runtime)));
    Query rows(runtime, "SELECT key,value FROM app_settings ORDER BY key");
    while (rows.next()) {
        const auto key = std::string(rows.text(0)), value = std::string(rows.text(1));
        if (key.starts_with("startup.") || key.starts_with("core.")) continue;
        if (sameDestinations && (key == ScrobbleDestinationConfig::documentSettingKey() || key == "lastfm.enabled"
                || key == "listenbrainz.enabled")) continue;
        Query held(library, "SELECT value FROM app_settings WHERE key=?1", key);
        const bool known = held.next();
        if (known ? held.text(0) == value : value.empty()) continue;
        const auto merged = known && key != ScrobbleDestinationConfig::documentSettingKey()
            ? combined(key, held.text(0), value) : value;
        if (!known || held.text(0) != merged) save(key, merged);
    }
    if (hasTable(runtime, "scrobbler_session_routes")) {
        library.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_routes("
                     "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, account TEXT NOT NULL)");
        Query routes(runtime, "SELECT id,backend,slot,account FROM scrobbler_session_routes ORDER BY id");
        while (routes.next()) {
            if (Query(library, "SELECT 1 FROM scrobbler_session_routes WHERE id=?1 AND backend=?2 AND slot=?3 AND account=?4",
                    routes.text(0), routes.text(1), routes.text(2), routes.text(3)).next()) continue;
            write(library, "INSERT OR REPLACE INTO scrobbler_session_routes VALUES(?1,?2,?3,?4)",
                routes.text(0), routes.text(1), routes.text(2), routes.text(3));
            changes.carry("settings");
        }
    }
    Query profiles(runtime, "SELECT name,weights_json FROM radio_weight_profiles ORDER BY name");
    while (profiles.next()) {
        if (Query(library, "SELECT 1 FROM radio_weight_profiles WHERE name=?1 AND weights_json=?2",
                profiles.text(0), profiles.text(1)).next()) continue;
        write(library, "INSERT OR REPLACE INTO radio_weight_profiles VALUES(?1,?2,datetime('now'))",
            profiles.text(0), profiles.text(1));
        changes.carry("settings");
    }

    std::set<std::string> folders;
    Query roots(runtime, "SELECT path,name,scan_enabled,library_enabled FROM scan_roots ORDER BY id");
    while (roots.next()) {
        const auto path = std::string(roots.text(0));
        folders.insert(path);
        std::string held;
        bool scan = roots.integer(2) != 0, known = false, shown = false, same = false;
        const auto name = roots.null(1) ? std::nullopt : std::optional(roots.text(1));
        Query rowsHeld(library, "SELECT path,name,scan_enabled,library_enabled FROM scan_roots");
        while (!known && rowsHeld.next()) {
            if (corePath(rowsHeld.text(0)) != corePath(path)) continue;
            known = true;
            held = rowsHeld.text(0);
            shown = rowsHeld.integer(3) != 0;
            // An isolated upgrade turns every scan off, so only a switch that is on says anything.
            if (!newer.settingsCopied && !scan) scan = rowsHeld.integer(2) != 0;
            same = scan == (rowsHeld.integer(2) != 0) && shown == (roots.integer(3) != 0)
                && rowsHeld.null(1) == roots.null(1) && rowsHeld.text(1) == roots.text(1);
        }
        if (same) continue;
        if (known)
            write(library, "UPDATE scan_roots SET name=?2,scan_enabled=?3,library_enabled=?4,updated_at=datetime('now') WHERE path=?1",
                held, name, RowId(scan), roots.integer(3));
        else
            write(library, R"(INSERT INTO scan_roots(path,name,scan_enabled,library_enabled,created_at,updated_at)
                VALUES(?1,?2,?3,?4,datetime('now'),datetime('now')))", path, name, RowId(scan), roots.integer(3));
        changes.carry("music_folders");
    }
    std::vector<std::string> gone;
    Query former(library, "SELECT path FROM scan_roots");
    while (former.next())
        if (!folders.contains(corePath(former.text(0)))) gone.emplace_back(former.text(0));
    for (const auto &path : gone) {
        write(library, "DELETE FROM scan_roots WHERE path=?1", path);
        changes.carry("music_folders");
    }
}

Transfer::Row Transfer::project(const Sql &library, const PlaylistEditorRow &source)
{
    const auto body = decodeRecord(source.body);
    Row row;
    row.sourceText = textOf(body, "text");
    const auto *display = member(body, "display");
    row.title = textOf(display, "title");
    row.artist = textOf(display, "artist");
    row.album = textOf(display, "album");
    row.durationMs = integer(member(display, "duration_ms"));
    if (source.comment) row.comment = *source.comment;
    std::vector<std::string> candidates;
    std::string review, media;
    const auto read = [&](const Value &evidence, bool latest) {
        const auto *value = member(evidence, "value");
        if (textMember(evidence, "class") != "private" || !get<Value::Map>(value)) return;
        if (!latest && row.sourceText.empty()) row.sourceText = textOf(value, "source_text");
        if (member(value, "query")) row.query = textOf(value, "query");
        if (member(value, "external_id")) row.externalId = textOf(value, "external_id");
        if (member(value, "added_at")) row.addedAt = integer(member(value, "added_at"));
        if (member(value, "modified_at")) row.modifiedAt = integer(member(value, "modified_at"));
        const auto *paths = member(value, "candidates");
        const auto *cleared = get<bool>(member(value, "candidates_cleared"));
        if (paths || (cleared && *cleared)) candidates.clear();
        for (const auto &path : items(paths))
            if (const auto *local = get<std::string>(&path)) candidates.push_back(*local);
        if (!latest) return;
        row.annotated = true;
        review = textOf(value, "review_status");
        media = textOf(value, "media_uri");
    };
    if (!source.legacyMatch.empty()) read(decodeRecord(source.legacyMatch), false);
    if (!source.editorMetadata.empty()) read(decodeRecord(source.editorMetadata), true);
    row.reviewed = !review.empty();
    if (!candidates.empty()) {
        Json list = Json::array();
        for (const auto &path : candidates) list.push_back(spelling(path));
        row.candidates = nj::dumpJson(list);
    }
    const auto status = textMember(body, "status");
    if (status == "resolved") {
        const auto bound = textOf(body, "bound_to");
        if (const auto file = filePaths.find(bound); file != filePaths.end()) row.path = file->second;
        if (row.path.empty() && !media.empty()) row.path = media;
        if (row.path.empty()) row.path = bestPath(library, textMember(body, "recording"));
        row.status = row.path.empty() ? "missing" : review == "approximate" ? "approx" : "matched";
    } else if (status == "missing") {
        row.status = "missing";
    } else {
        row.status = review == "multi_match" || (review.empty() && !candidates.empty()) ? "multi" : "pending";
    }
    return row;
}

bool sameMatch(const Value &before, const Value &after)
{
    for (const auto *key : {"recording", "status", "bound_to"})
        if (textMember(before, key) != textMember(after, key)) return false;
    const auto *was = member(before, "display");
    const auto *is = member(after, "display");
    for (const auto *key : {"title", "artist", "album"})
        if (textOf(was, key) != textOf(is, key)) return false;
    return integer(member(was, "duration_ms")) == integer(member(is, "duration_ms"));
}

void Transfer::playlists(const Sql &library)
{
    const Sql store(older.playlists, true);
    Transaction transaction(store);
    struct Current {
        std::string id, name, description;
        std::int64_t created, updated;
    };
    std::vector<Current> current;
    std::set<std::string> active;
    {
        Query rows(coreSql, R"(SELECT i.public_id,p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
            WHERE p.kind='playlist' AND p.retired=0 ORDER BY p.playlist_rid)");
        while (rows.next()) {
            const auto header = decodeRecord(rows.bytes(1));
            current.push_back({std::string(rows.text(0)), textOf(header, "name"), textOf(header, "description"),
                integer(member(header, "created_at")), integer(member(header, "updated_at"))});
            active.insert(current.back().id);
        }
    }
    std::set<std::string> touched;
    for (const auto &section : adoptedPlaylists) {
        const auto id = textOf(section.header, "playlist");
        const auto row = playlistRows.find(id);
        if (active.contains(id) || row == playlistRows.end()) continue;
        write(store, "DELETE FROM playlist_items WHERE playlist_id=?1", RowId(row->second));
        write(store, "DELETE FROM playlists WHERE id=?1", RowId(row->second));
        playlistRows.erase(row);
        changes.carry("playlists");
    }

    for (const auto &list : current) {
        check();
        bool changed = false;
        const auto updated = list.updated > 0 ? list.updated : nowSeconds();
        if (!playlistRows.contains(list.id)) {
            write(store, "INSERT INTO playlists(name,comment,created_at,updated_at) VALUES(?1,?2,?3,?4)", list.name,
                nullable(list.description), RowId(list.created > 0 ? list.created : updated), RowId(updated));
            playlistRows.emplace(list.id, store.inserted());
            changed = true;
        }
        const RowId playlist = playlistRows.at(list.id);
        {
            Query held(store, "SELECT name,comment FROM playlists WHERE id=?1", playlist);
            if (!held.next()) fail(CoreErrorCode::Storage, "An older playlist is missing from its copy");
            changed |= held.text(0) != list.name || held.text(1) != list.description;
        }
        if (changed)
            write(store, "UPDATE playlists SET name=?2,comment=?3 WHERE id=?1", playlist, list.name, nullable(list.description));

        std::vector<std::pair<RowId, RowId>> former; // Row and ordinal.
        {
            Query rows(store, "SELECT id,ordinal FROM playlist_items WHERE playlist_id=?1 ORDER BY ordinal,id", playlist);
            while (rows.next()) former.emplace_back(rows.integer(0), rows.integer(1));
        }
        std::vector<RowId> order;
        checkedResult(core.visitPlaylistEditorRows(list.id, [&](const PlaylistEditorRow &source) {
            const auto body = decodeRecord(source.body);
            const auto occurrence = textOf(body, "id");
            const auto place = placeRows.find(occurrence);
            const auto adopted = adoptedPlaces.find(occurrence);
            auto row = project(library, source);
            const auto olderPath = [&] {
                if (row.path.empty() || isServiceMedia(row.path)) return row.path;
                return olderTrack(library, row.path);
            };
            if (place == placeRows.end()) {
                if (row.path.empty() && textMember(body, "status") == "resolved")
                    changes.keep("places_without_a_file", songName(row.artist, row.title));
                write(store, R"(INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,artist_snapshot,
                    album_snapshot,duration_ms,added_at,modified_at,comment,query,status,candidates,external_id,source_text)
                    VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15))", playlist, RowId(order.size()),
                    nullable(olderPath()), nullable(row.title), nullable(row.artist), nullable(row.album),
                    RowId(row.durationMs), RowId(row.addedAt > 0 ? row.addedAt : updated),
                    RowId(row.modifiedAt > 0 ? row.modifiedAt : updated), nullable(row.comment), nullable(row.query),
                    row.status, nullable(row.candidates), nullable(row.externalId), nullable(row.sourceText));
                order.push_back(store.inserted());
                placeRows.emplace(occurrence, order.back());
                changed = true;
                return;
            }
            const RowId id = place->second;
            order.push_back(id);
            const bool rematched = adopted == adoptedPlaces.end() || !sameMatch(*adopted->second, body);
            if (rematched || row.reviewed) {
                const auto path = olderPath();
                Query held(store, R"(SELECT coalesce(track_path,''),coalesce(title_snapshot,''),coalesce(artist_snapshot,''),
                    coalesce(album_snapshot,''),duration_ms,status,coalesce(candidates,''),coalesce(query,'')
                    FROM playlist_items WHERE id=?1)", id);
                held.next();
                // A place without a match has no file. A match whose file is unknown here keeps the older one.
                const auto status = textMember(body, "status");
                const bool cleared = rematched && path.empty() && status != "resolved" && status != "missing";
                const bool same = (path.empty() ? !cleared || held.text(0).empty() : held.text(0) == path) && held.text(1) == row.title
                    && held.text(2) == row.artist && held.text(3) == row.album && held.integer(4) == row.durationMs
                    && held.text(5) == row.status && held.text(6) == row.candidates && held.text(7) == row.query;
                if (!same) {
                    write(store, R"(UPDATE playlist_items SET track_path=CASE WHEN ?11 THEN NULL ELSE coalesce(?2,track_path) END,title_snapshot=?3,
                        artist_snapshot=?4,album_snapshot=?5,duration_ms=?6,status=?7,candidates=?8,query=?9,
                        modified_at=?10,scan_missing=0 WHERE id=?1)", id, nullable(path), nullable(row.title),
                        nullable(row.artist), nullable(row.album), RowId(row.durationMs), row.status,
                        nullable(row.candidates), nullable(row.query), RowId(row.modifiedAt > 0 ? row.modifiedAt : updated),
                        RowId(cleared));
                    changed = true;
                }
            }
            Query comment(store, "SELECT coalesce(comment,'') FROM playlist_items WHERE id=?1", id);
            if (comment.next() && comment.text(0) != row.comment) {
                write(store, "UPDATE playlist_items SET comment=?2,modified_at=?3 WHERE id=?1", id, nullable(row.comment),
                    RowId(row.modifiedAt > 0 ? row.modifiedAt : updated));
                changed = true;
            }
        }, stopped));

        std::vector<RowId> before;
        for (const auto &[row, ordinal] : former) before.push_back(row);
        if (order != before) {
            const std::set<RowId> kept(order.begin(), order.end());
            for (const auto row : before)
                if (!kept.contains(row)) write(store, "DELETE FROM playlist_items WHERE id=?1", row);
            for (std::size_t place = 0; place < order.size(); ++place)
                write(store, "UPDATE playlist_items SET ordinal=?2 WHERE id=?1 AND ordinal<>?2", order[place], RowId(place));
            changed = true;
        }
        if (!changed) continue;
        write(store, "UPDATE playlists SET updated_at=?2 WHERE id=?1", playlist, RowId(updated));
        changes.carry("playlists");
    }
    transaction.commit();
}

Transfer::QueueCopy Transfer::planQueue(const Sql &library, const CoreQueueDocument &document)
{
    const auto &meta = document.metadata;
    QueueCopy copy{document.id, document.role, {}, {}};
    auto index = meta.currentIndex, next = meta.playNextIndex;
    for (std::size_t place = 0; place < document.occurrences.size(); ++place) {
        const auto &source = document.occurrences[place];
        const auto *display = member(source.body, "display");
        const auto occurrence = textOf(source.body, "id"), bound = textOf(source.body, "bound_to");
        const auto recording = textOf(source.body, "recording");
        Track track;
        track.title = textOf(display, "title");
        track.artistName = textOf(display, "artist");
        track.albumTitle = textOf(display, "album");
        track.durationMs = integer(member(display, "duration_ms"));
        if (const auto file = filePaths.find(bound); file != filePaths.end()) track.path = file->second;
        if (track.path.empty()) track.path = textOf(source.privateHints, "media_uri");
        if (track.path.empty()) {
            for (const auto &evidence : checkedResult(core.evidenceFor(occurrence, playlistItemMetadataKind, 1)))
                track.path = textOf(member(decodeRecord(evidence.body), "value"), "media_uri");
        }
        if (track.path.empty() && !recording.empty()) track.path = bestPath(library, recording);
        if (track.path.empty()) {
            changes.keep("queue_places_without_a_file", songName(track.artistName, track.title));
            if (std::cmp_less(copy.tracks.size(), index)) --index;
            if (std::cmp_less(copy.tracks.size(), next)) --next;
            continue;
        }
        if (isServiceMedia(track.path)) {
            track.extensionConnectionId = textOf(source.privateHints, "extension_connection");
            if (track.extensionConnectionId.empty()) track.extensionConnectionId = textOf(source.body, "connection");
        } else {
            track.path = olderTrack(library, track.path);
        }
        copy.tracks.push_back({occurrence, std::move(track)});
    }
    const auto size = static_cast<std::int64_t>(copy.tracks.size());
    index = std::clamp<std::int64_t>(index, -1, size - 1);
    next = index < 0 ? -1 : std::clamp<std::int64_t>(next, index + 1, size);
    const auto playlist = playlistRows.find(meta.sourcePlaylist);
    const bool sourced = playlist != playlistRows.end();
    copy.body = Json{
        {"id", meta.key},
        {"name", meta.name},
        {"savedAt", meta.savedAt},
        {"index", index},
        {"playNextInsertIndex", next},
        {"sourceKind", meta.sourceKind == "playlist" && !sourced ? std::string("queue") : meta.sourceKind},
        {"sourcePlaylistId", std::to_string(sourced ? playlist->second : 0)},
        {"sourceName", meta.sourceName},
    };
    if (document.role == "radio") copy.body["source"] = "radio";
    return copy;
}

void Transfer::readDetours(const Json &body, const char *temporary,
    const std::function<std::string(const std::string &)> &named, Detours &into) const
{
    for (const auto &[key, ids] : {std::pair{temporary, &into.temporary}, {"generated", &into.generated}})
        for (const auto &id : nj::getStringList(body, key))
            if (auto name = named(id); !name.empty()) ids->insert(std::move(name));
    const auto provenance = nj::getObjectOrEmpty(body, "generated_provenance");
    for (auto entry = provenance.begin(); entry != provenance.end(); ++entry)
        if (const auto name = named(entry.key()); !name.empty()) into.provenance[name] = entry.value();
    if (const auto run = nj::getString(body, "autoplay_run"); !run.empty()) {
        into.run = run;
        into.via = nj::getString(body, "autoplay_via");
    }
}

// The upgrade leaves the marks of the older queue out, so they are found again by place.
void Transfer::readOlderDetours()
{
    const auto live = std::ranges::find_if(adoptedQueues, [](const auto &section) {
        return textOf(member(member(section.header, "extensions"), recoveryQueueKey), "role") == "current";
    });
    if (live == adoptedQueues.end()) return;
    const Sql state(older.state, false);
    Query row(state, "SELECT value FROM settings WHERE key='queue.state'");
    const auto body = nj::parseJsonObject(row.next() ? row.text(0) : std::string_view()).value_or(Json::object());
    std::map<std::string, std::string> names;
    auto place = live->occurrences.begin();
    for (const auto &track : nj::getArrayOrEmpty(body, "tracks")) {
        if (nj::getString(track, "path").empty()) continue;
        if (place == live->occurrences.end()) return;
        names.emplace(nj::getString(track, "occurrenceId"), textOf(*place++, "id"));
    }
    readDetours(body, "ephemeral", [&](const auto &id) {
        const auto found = names.find(id);
        return found == names.end() ? std::string() : found->second;
    }, olderDetours);
}

void Transfer::planQueues(const Sql &library)
{
    detours = {};
    currentQueue.reset();
    newQueues.clear();
    activeQueues.clear();
    std::map<std::string, const AdoptedSection *> adopted;
    for (const auto &section : adoptedQueues) adopted.emplace(textOf(section.header, "playlist"), &section);
    const auto live = checkedResult(core.currentQueue());
    const auto adoptedLive = std::ranges::find_if(adoptedQueues, [](const auto &section) {
        return textOf(member(member(section.header, "extensions"), recoveryQueueKey), "role") == "current";
    });
    if (live) {
        activeQueues.insert(live->id);
        bool same = false;
        if (adoptedLive != adoptedQueues.end() && textOf(adoptedLive->header, "playlist") == live->id) {
            const auto *meta = member(member(adoptedLive->header, "extensions"), recoveryQueueKey);
            same = std::ranges::equal(live->occurrences, adoptedLive->occurrences, {},
                    [](const auto &row) { return textOf(row.body, "id"); }, [](const auto &row) { return textOf(row, "id"); })
                && integer(member(meta, "current_index"), -1) == live->metadata.currentIndex
                && integer(member(meta, "play_next_index"), -1) == live->metadata.playNextIndex
                && textOf(meta, "source_kind") == live->metadata.sourceKind;
        }
        detours = olderDetours;
        const Sql runtime(newer.runtimeState, false);
        Query row(runtime, "SELECT value FROM settings WHERE key='queue.ephemeral'");
        const auto marks = nj::parseJsonObject(row.next() ? row.text(0) : std::string_view()).value_or(Json::object());
        if (nj::getString(marks, "key") == live->metadata.key)
            readDetours(marks, "ids", [](const auto &id) { return id; }, detours);
        same = same && detours.temporary == olderDetours.temporary && detours.generated == olderDetours.generated;
        if (!same && (adoptedLive != adoptedQueues.end() || !live->occurrences.empty()))
            currentQueue = planQueue(library, *live);
    } else if (adoptedLive != adoptedQueues.end()) {
        currentQueue = QueueCopy{{}, "current", Json{{"index", -1}, {"playNextInsertIndex", -1},
            {"sourceKind", "queue"}, {"sourcePlaylistId", "0"}}, {}};
    }
    for (const auto &queue : checkedResult(core.savedQueues())) {
        activeQueues.insert(queue.id);
        if (!adopted.contains(queue.id) && !writtenQueues.contains(queue.id))
            newQueues.push_back(planQueue(library, queue));
    }
}

Json Transfer::queueTracks(const QueueCopy &queue, bool occurrences) const
{
    ::Database library("go-back-" + nj::randomUuidV4());
    if (!library.open(older.library)) StartupStorage::fail("library", older.library, library.lastError());
    std::vector<std::string> paths;
    for (const auto &row : queue.tracks) paths.push_back(row.track.path);
    const auto rows = library.tracksForPaths(paths);
    Json tracks = Json::array();
    for (std::size_t i = 0; i < queue.tracks.size(); ++i) {
        const auto &source = queue.tracks[i];
        const bool held = i < rows.size() && !rows[i].path.empty();
        auto track = QueueSession::snapshotTrackToJson(held ? rows[i] : source.track, false);
        if (occurrences) track["occurrenceId"] = source.occurrence;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

void Transfer::writeQueues(const Sql &state)
{
    const auto setting = [&](std::string_view key) {
        Query row(state, "SELECT value FROM settings WHERE key=?1", key);
        return row.next() ? std::string(row.text(0)) : std::string();
    };
    const auto save = [&](std::string_view key, const std::string &value) {
        if (setting(key) == value) return false;
        write(state, R"(INSERT INTO settings(key,value,updated_at) VALUES(?1,?2,datetime('now')) ON CONFLICT(key)
            DO UPDATE SET value=excluded.value,updated_at=excluded.updated_at)", key, value);
        return true;
    };
    if (currentQueue) {
        const auto &body = currentQueue->body;
        const auto id = nj::getString(body, "id");
        Json document{
            {"tracks", queueTracks(*currentQueue, true)},
            {"queueId", id},
            {"queueSourceKind", nj::getString(body, "sourceKind")},
            {"queueSourcePlaylistId", nj::getString(body, "sourcePlaylistId")},
            {"queueSourceName", nj::getString(body, "sourceName")},
        };
        for (const auto &row : currentQueue->tracks) {
            if (detours.temporary.contains(row.occurrence)) document["ephemeral"].push_back(row.occurrence);
            if (!detours.generated.contains(row.occurrence)) continue;
            document["generated"].push_back(row.occurrence);
            if (const auto *source = nj::findField(detours.provenance, row.occurrence))
                document["generated_provenance"][row.occurrence] = *source;
        }
        if (nj::hasField(document, "generated") && !detours.run.empty()) {
            document["autoplay_run"] = detours.run;
            document["autoplay_via"] = detours.via;
        }
        const bool structure = save("queue.state", nj::dumpJsonSafe(document));
        const bool cursor = save("queue.cursor", nj::dumpJsonSafe(Json{
            {"queueId", id},
            {"index", nj::getInt64(body, "index", -1)},
            {"playNextInsertIndex", nj::getInt64(body, "playNextInsertIndex", -1)},
        }));
        if (structure || cursor) changes.carry("current_queue");
    }

    auto root = nj::parseJsonObject(setting("queue.snapshots")).value_or(Json::object());
    std::int64_t changed = 0;
    // A queue the upgrade brought in keeps its text for as long as Core keeps it.
    const auto dropped = [&](const Json &body, bool saved) {
        const auto id = nj::getString(body, "id"), name = nj::getString(body, "name");
        for (const auto &section : adoptedQueues) {
            const auto *extensions = member(section.header, "extensions");
            const auto role = textOf(member(extensions, recoveryQueueKey), "role");
            const bool matches = saved
                ? role == "saved" && textOf(member(extensions, recoveryQueueKey), "name") == name
                : (role == "auto" || role == "radio") && !id.empty()
                    && textOf(member(extensions, legacySourceKey), "queue_id") == id;
            if (matches) return !activeQueues.contains(textOf(section.header, "playlist"));
        }
        return false;
    };
    for (const auto *category : {"saved", "backlog", "radioBacklog"}) {
        Json kept = Json::array();
        for (const auto &body : nj::getArrayOrEmpty(root, category)) {
            const bool written = std::ranges::any_of(newQueues, [&](const auto &queue) {
                return queue.role == "saved" && std::string_view(category) == "saved"
                    && nj::getString(queue.body, "name") == nj::getString(body, "name");
            });
            if (body.is_object() && !writtenQueues.contains(nj::getString(body, "id"))
                && (written || dropped(body, std::string_view(category) == "saved"))) ++changed;
            else kept.push_back(body);
        }
        if (nj::findField(root, category)) root[category] = std::move(kept);
    }
    if (const auto previous = nj::getObjectOrEmpty(root, "previous"); !previous.empty() && dropped(previous, false)) {
        root.erase("previous");
        ++changed;
    }
    // Core lists the newest first, which is also the order of the older lists.
    for (auto queue = newQueues.rbegin(); queue != newQueues.rend(); ++queue) {
        writtenQueues.insert(queue->id);
        writtenQueues.insert(nj::getString(queue->body, "id"));
        if (queue->tracks.empty()) continue;
        auto body = queue->body;
        body["tracks"] = queueTracks(*queue, false);
        const char *category = queue->role == "saved" ? "saved" : queue->role == "radio" ? "radioBacklog" : "backlog";
        Json list = queue->role == "saved" ? nj::getArrayOrEmpty(root, category) : Json::array({body});
        if (queue->role == "saved") {
            list.push_back(std::move(body));
        } else {
            for (const auto &held : nj::getArrayOrEmpty(root, category)) list.push_back(held);
        }
        root[category] = std::move(list);
        ++changed;
    }
    if (changed && save("queue.snapshots", nj::dumpJsonSafe(root))) changes.carry("saved_queues", changed);
}

void Transfer::stateChanges()
{
    const Sql state(older.state, true);
    const Sql runtime(newer.runtimeState, false);
    Transaction transaction(state);
    const auto ownForm = [](std::string_view key) {
        static constexpr std::string_view keys[] = {"queue.state", "queue.cursor", "queue.snapshots",
            "queue.ephemeral", "queue.observed"};
        return std::ranges::contains(keys, key) || key.starts_with("startup.") || key.starts_with("core.");
    };
    std::set<std::string> current;
    Query rows(runtime, "SELECT key,value FROM settings ORDER BY key");
    while (rows.next()) {
        const auto key = std::string(rows.text(0));
        if (ownForm(key)) continue;
        current.insert(key);
        if (Query(state, "SELECT 1 FROM settings WHERE key=?1 AND value=?2", key, rows.text(1)).next()) continue;
        write(state, R"(INSERT INTO settings(key,value,updated_at) VALUES(?1,?2,datetime('now')) ON CONFLICT(key)
            DO UPDATE SET value=excluded.value,updated_at=excluded.updated_at)", key, rows.text(1));
        changes.carry("settings");
    }
    if (newer.settingsCopied) {
        std::vector<std::string> removed;
        Query former(state, "SELECT key FROM settings");
        while (former.next()) {
            const auto key = std::string(former.text(0));
            if (!ownForm(key) && !current.contains(key)) removed.push_back(key);
        }
        for (const auto &key : removed) {
            write(state, "DELETE FROM settings WHERE key=?1", key);
            changes.carry("settings");
        }
    }
    writeQueues(state);
    transaction.commit();
}

void Transfer::libraryChanges()
{
    const Sql library(older.library, true);
    Transaction transaction(library);
    ratings(library);
    flags(library);
    loves(library);
    newerOnly(library);
    pins(library);
    genres(library);
    librarySettings(library);
    playlists(library);
    planQueues(library);
    transaction.commit();
}

void Transfer::listens(ListenHistoryStore &store)
{
    Query adopted(historySql, R"(SELECT s.public_id,r.body FROM history_evidence e JOIN history_record r ON r.rid=e.rid
        JOIN history_identity s ON s.rid=e.subject_rid WHERE e.kind='org.muzaiten.native-row/1')");
    while (adopted.next()) {
        const auto body = decodeRecord(adopted.bytes(1));
        listenRows.emplace(adopted.text(0), integer(member(member(body, "value"), "rowid")));
    }

    imported.clear();
    Query found(historySql, R"(SELECT l.public_id,l.witness,l.recording_id,l.file_id,r.body,s.body
        FROM history_listen l JOIN history_record r ON r.rid=l.rid
        LEFT JOIN history_runtime s ON s.event_id=l.public_id AND s.kind='native-snapshot'
        ORDER BY l.utc_order,l.public_id)");
    while (found.next()) {
        check();
        const auto body = decodeRecord(found.bytes(4));
        if (textMember(body, "origin") == sourceOrigin) continue;
        const auto id = std::string(found.text(0));
        if (listenRows.contains(id)) continue;
        const auto at = integer(member(member(body, "at"), "utc")) / 1000;
        const auto *display = member(body, "display");
        const auto title = textOf(display, "title"), artist = textOf(display, "artist");
        std::string path;
        if (const auto file = filePaths.find(std::string(found.text(3))); file != filePaths.end()) path = file->second;
        else if (const auto paths = recordingPaths.find(canonical(found.text(2))); paths != recordingPaths.end())
            path = *paths->second.begin();
        if (found.text(1) == "native-player") {
            Track track;
            const auto snapshot = found.bytes(5);
            if (!snapshot.empty())
                track = ListenHistoryStore::trackFromSnapshot(nj::parseJsonObject(std::string_view(
                    reinterpret_cast<const char *>(snapshot.data()), snapshot.size())).value_or(Json::object()));
            if (track.title.empty() && track.filename.empty()) track.title = title;
            if (track.artistName.empty()) track.artistName = artist;
            if (track.albumTitle.empty()) track.albumTitle = textOf(display, "album");
            if (track.durationMs <= 0) track.durationMs = integer(member(display, "duration_ms"));
            if (track.path.empty()) track.path = path;
            if (!isServiceMedia(track.path)) track.path = spelling(track.path);
            // The older player holds one listen for a second, an artist and a title.
            if (const auto row = store.recordListen(track, at, {}); row > 0) {
                listenRows.emplace(id, row);
                changes.carry("listens");
            } else {
                unplacedListens.insert(id);
                changes.keep("listens", songName(artist, title));
            }
            continue;
        }
        std::optional<Json> provider;
        Query evidence(historySql, R"(SELECT r.body FROM history_evidence e JOIN history_record r ON r.rid=e.rid
            JOIN history_identity s ON s.rid=e.subject_rid WHERE s.public_id=?1 AND e.kind='provider-row/1' LIMIT 1)", id);
        if (evidence.next()) {
            const auto observed = decodeRecord(evidence.bytes(0));
            if (const auto *raw = get<Bytes>(member(observed, "value")))
                if (auto parsed = nj::parseJsonObject(std::string_view(reinterpret_cast<const char *>(raw->data()), raw->size())))
                    provider = std::move(*parsed);
        }
        if (!provider) {
            changes.keep("listens_from_elsewhere", songName(artist, title));
            continue;
        }
        imported.push_back({canonical(found.text(2)), {nj::getString(*provider, "provider"), at, title, artist, textOf(display, "album"),
            nj::getString(*provider, "recording_mbid"), spelling(path), nj::getString(*provider, "row"),
            nj::getString(*provider, "account"), nj::dumpJson(nj::getObjectOrEmpty(*provider, "source_row"))}});
    }
}

// Forgetting a song with its imports covers every listen up to that moment, also one imported later.
void Transfer::importedListens(ListenHistoryStore &store)
{
    std::vector<ListenHistoryStore::ImportedListen> remaining;
    for (auto &[recording, row] : imported) {
        const auto covered = [&](const std::string &song) {
            const auto until = forgotten.find(song);
            return until != forgotten.end() && row.listenedAtSecs <= until->second;
        };
        if (!covered(recording) && !covered(row.matchedTrackPath)) remaining.push_back(std::move(row));
    }
    if (const auto added = store.recordImportedListens(remaining); added < 0)
        StartupStorage::fail("history", older.history, store.lastError());
    else if (added > 0)
        changes.carry("imported_listens", added);
}

void Transfer::countBaselines(ListenHistoryStore &store)
{
    using Key = std::pair<std::string, std::string>;
    std::map<std::string, std::map<Key, ListenHistoryStore::PlaycountBaseline>> latest;
    Query rows(historySql, R"(SELECT r.body FROM history_evidence e JOIN history_record r ON r.rid=e.rid
        WHERE e.kind='aggregate-count/1' ORDER BY e.rid)");
    while (rows.next()) {
        const auto body = decodeRecord(rows.bytes(0));
        if (textMember(body, "origin") == sourceOrigin) continue;
        const auto *value = member(body, "value");
        ListenHistoryStore::PlaycountBaseline row{textOf(value, "source"), textOf(value, "artist"), textOf(value, "title"),
            textOf(value, "recording_mbid"), {}, integer(member(value, "count")), integer(member(value, "synced_at")) / 1000};
        if (const auto paths = recordingPaths.find(canonical(text(member(value, "recording")))); paths != recordingPaths.end())
            row.matchedTrackPath = spelling(*paths->second.begin());
        auto &held = latest[row.source][{row.artist, row.title}];
        if (row.syncedAtSecs >= held.syncedAtSecs) held = std::move(row);
    }
    for (const auto &[source, counts] : latest) {
        std::map<Key, std::pair<std::int64_t, std::int64_t>> held;
        for (const auto &row : store.playcountBaselines(source))
            held.emplace(Key{row.artist, row.title}, std::pair{row.count, row.syncedAtSecs});
        for (const auto &[key, row] : counts) {
            const auto former = held.find(key);
            if (former != held.end() && (former->second.second > row.syncedAtSecs
                    || former->second == std::pair{row.count, row.syncedAtSecs})) continue;
            if (!store.upsertPlaycountBaseline(row)) StartupStorage::fail("history", older.history, store.lastError());
            changes.carry("play_counts");
        }
    }
}

void Transfer::events(ListenHistoryStore &store)
{
    if (eventsWritten) return;
    eventsWritten = true;
    std::int64_t plays = 0, removals = 0, picks = 0;
    const auto trackOf = [&](const Json &body) {
        auto track = ListenHistoryStore::trackFromSnapshot(nj::getObjectOrEmpty(body, "track"));
        if (!isServiceMedia(track.path)) track.path = spelling(track.path);
        return track;
    };
    Query rows(historySql, "SELECT kind,body FROM history_runtime ORDER BY sequence");
    while (rows.next()) {
        check();
        const auto kind = rows.text(0);
        // The upgrade put the older events first, each in its own order.
        if (kind == "play-event/1" && ++plays <= olderPlays) continue;
        if (kind == "org.muzaiten.queue-removal/1" && ++removals <= olderRemovals) continue;
        if (kind == "org.muzaiten.radio-pick/1" && ++picks <= olderPicks) continue;
        if (kind == "native-snapshot") continue;
        const auto bytes = rows.bytes(1);
        const auto parsed = nj::parseJsonObject(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
        if (!parsed) continue;
        const auto &body = *parsed;
        if (kind == "play-event/1") {
            const auto *completion = nj::findField(body, "completion");
            ListenHistoryStore::PlayEvent event;
            event.startedAtSecs = nj::getInt64(body, "started_at", 0);
            event.endedAtSecs = nj::getInt64(body, "ended_at", 0);
            event.playedMs = nj::getInt64(body, "played_ms", 0);
            event.durationMs = nj::getInt64(body, "duration_ms", 0);
            event.completion = completion && completion->is_number() ? nj::getDouble(body, "completion", -1.0) : -1.0;
            event.outcome = nj::getString(body, "outcome");
            event.userInitiated = nj::getBool(body, "user_initiated", false);
            event.source = nj::getString(body, "source");
            event.shuffleMode = nj::getString(body, "shuffle_mode");
            event.track = trackOf(body);
            event.previousTrackPath = spelling(nj::getString(body, "previous"));
            event.sessionId = nj::getString(body, "session_id");
            if (store.recordPlayEvent(event) > 0) changes.carry("play_records");
            else changes.keep("play_records");
        } else if (kind == "org.muzaiten.queue-removal/1") {
            ListenHistoryStore::QueueRemovalEvent event;
            event.occurredAtSecs = nj::getInt64(body, "occurred_at", 0);
            event.track = trackOf(body);
            event.wasRadioPick = nj::getBool(body, "was_radio_pick", false);
            event.wasUnheard = nj::getBool(body, "was_unheard", false);
            event.radioActive = nj::getBool(body, "radio_active", false);
            if (store.recordQueueRemoval(event)) changes.carry("play_records");
            else changes.keep("play_records");
        } else if (kind == "org.muzaiten.radio-pick/1") {
            ListenHistoryStore::RadioPickEvent event;
            event.occurredAtSecs = nj::getInt64(body, "occurred_at", 0);
            event.track = trackOf(body);
            event.sessionKind = nj::getString(body, "session_kind");
            event.exploration0To100 = nj::getInt(body, "exploration", 0);
            event.weightsJson = nj::dumpJson(nj::getObjectOrEmpty(body, "weights"));
            for (const auto &component : nj::getArrayOrEmpty(body, "components"))
                event.components.push_back(ListenHistoryStore::RadioPickComponent{
                    nj::getString(component, "name"), nj::getDouble(component, "value", 0.0)});
            event.score = nj::getDouble(body, "score", 0.0);
            if (store.recordRadioPick(event)) changes.carry("play_records");
            else changes.keep("play_records");
        } else if (kind == "org.muzaiten.forget-behavior/1") {
            std::vector<std::string> paths;
            for (const auto &path : nj::getStringList(body, "paths")) paths.push_back(spelling(path));
            const bool imports = nj::getBool(body, "include_imported", false);
            if (imports) {
                auto songs = paths;
                for (const auto *key : {"recording", "observed_recording"})
                    if (const auto id = nj::getString(body, key); !id.empty()) songs.push_back(canonical(id));
                for (const auto &song : songs) {
                    auto &until = forgotten[song];
                    until = std::max(until, nj::getInt64(body, "occurred_at", 0));
                }
            }
            if (store.forgetTrackBehavior(paths, imports) > 0)
                changes.carry("forgotten_songs");
        }
    }

    ::Database library("go-back-" + nj::randomUuidV4());
    if (!library.open(older.library)) StartupStorage::fail("library", older.library, library.lastError());
    for (const auto &change : ratingChanges) {
        ListenHistoryStore::RatingEvent event;
        event.occurredAtSecs = change.at > 0 ? change.at / 1000 : nowSeconds();
        event.track = library.trackForPath(spelling(change.path));
        if (event.track.path.empty()) event.track.path = spelling(change.path);
        event.hasOldUserRating = change.oldUser.has_value();
        event.oldUserRating0To100 = static_cast<int>(change.oldUser.value_or(-1));
        event.oldEffectiveRating0To100 = static_cast<int>(change.oldEffective.value_or(-1));
        event.newRating0To100 = static_cast<int>(change.rating.value_or(-1));
        event.sourceSurface = "go-back";
        if (!store.recordRatingEvent(event)) StartupStorage::fail("history", older.history, store.lastError());
    }
}

// The delivery ledger decides. A listen it settled is never owed again, and one
// it still holds is owed once.
void Transfer::deliveries()
{
    if (newer.deliveries.empty()) return;
    const Sql store(older.history, true);
    const Sql ledger(newer.deliveries, false);
    const auto generation = newer.selected.corePath().generationId().text();
    // A service can have accepted a listen just before the ledger was closed.
    std::set<std::pair<std::string, std::string>> accepted;
    constexpr std::string_view ackPrefix = "pending-ack/";
    Query receipts(ledger, "SELECT key,value FROM scrobble_meta WHERE key GLOB 'pending-ack/*' AND value<>''");
    while (receipts.next()) {
        const auto ack = ScrobbleDeliveryStore::parsePendingAck(receipts.text(1));
        if (!ack) fail(CoreErrorCode::Rejected, "A scrobble acknowledgement cannot be read");
        const auto destination = std::string(receipts.text(0).substr(ackPrefix.size()));
        for (const auto *ids : {&ack->acceptedIds, &ack->skippedIds})
            for (const auto &id : *ids) accepted.emplace(destination, id);
    }

    Transaction transaction(store);
    std::vector<std::pair<RowId, std::string>> owed;
    {
        Query unsent(store, "SELECT listen_id,destination_id FROM listen_deliveries WHERE sent=0");
        while (unsent.next()) owed.emplace_back(unsent.integer(0), unsent.text(1));
    }
    for (const auto &[row, destination] : owed) {
        const auto id = "legacy:" + std::to_string(row);
        Query held(ledger, "SELECT ready,sent FROM scrobble_delivery WHERE generation_id=?1 AND listen_id=?2 AND destination_id=?3",
            ScrobbleDeliveryStore::legacyGeneration, id, destination);
        const bool known = held.next();
        if (!known && ownDeliveries.contains({row, destination})) continue;
        const bool sent = accepted.contains({destination, id}) || (known && held.integer(1) != 0);
        if (known && !sent && held.integer(0) != 0) continue;
        if (sent)
            write(store, "UPDATE listen_deliveries SET sent=1 WHERE listen_id=?1 AND destination_id=?2", row, destination);
        else
            write(store, "DELETE FROM listen_deliveries WHERE listen_id=?1 AND destination_id=?2", row, destination);
        changes.carry("deliveries");
    }
    Query own(ledger, "SELECT listen_id,destination_id,sent FROM scrobble_delivery WHERE generation_id=?1 ORDER BY listened_at,listen_id",
        generation);
    while (own.next()) {
        const auto id = std::string(own.text(0)), destination = std::string(own.text(1));
        const bool sent = own.integer(2) != 0 || accepted.contains({destination, id});
        const auto row = listenRows.find(id);
        if (row == listenRows.end()) { // It has no place, or never reached the history and was never heard.
            if (!sent && unplacedListens.contains(id)) changes.keep("waiting_scrobbles");
            continue;
        }
        ownDeliveries.emplace(row->second, destination);
        Query held(store, "SELECT sent FROM listen_deliveries WHERE listen_id=?1 AND destination_id=?2",
            RowId(row->second), destination);
        const bool known = held.next();
        if (known && (held.integer(0) != 0 || !sent)) continue;
        write(store, R"(INSERT INTO listen_deliveries(listen_id,destination_id,sent) VALUES(?1,?2,?3)
            ON CONFLICT(listen_id,destination_id) DO UPDATE SET sent=excluded.sent)", RowId(row->second), destination, RowId(sent));
        changes.carry("deliveries");
    }
    // A library restored from a recovery point sends nothing for the one before it.
    Query former(ledger, "SELECT listen_id,destination_id FROM scrobble_delivery WHERE generation_id NOT IN (?1,?2) AND ready=1 AND sent=0",
        generation, ScrobbleDeliveryStore::legacyGeneration);
    while (former.next())
        if (!accepted.contains({std::string(former.text(1)), std::string(former.text(0))})) changes.keep("waiting_scrobbles");
    transaction.commit();
}

void Transfer::historyChanges()
{
    {
        ListenHistoryStore store(older.history);
        if (!store.isOpen()) StartupStorage::fail("history", older.history, store.lastError());
        listens(store);
        countBaselines(store);
        events(store);
        importedListens(store);
    }
    deliveries();
}

void Transfer::read()
{
    readAdoptedSections();
    readOlderDetours();
    {
        const Sql library(older.library, false);
        indexSongs(library);
    }
    const Sql store(older.playlists, false);
    Query lists(store, "SELECT id,name FROM playlists ORDER BY id");
    for (const auto &section : adoptedPlaylists) {
        if (!lists.next() || lists.text(1) != textMember(section.header, "name"))
            fail(CoreErrorCode::WrongOwner, "The older playlists differ from the ones the upgrade brought in");
        playlistRows.emplace(textOf(section.header, "playlist"), lists.integer(0));
        for (const auto &place : section.occurrences) {
            const auto id = textOf(place, "id");
            adoptedPlaces.emplace(id, &place);
            placeRows.emplace(id, integer(member(member(member(place, "extensions"), legacySourceKey), "row")));
        }
    }
    if (lists.next())
        fail(CoreErrorCode::WrongOwner, "The older playlists differ from the ones the upgrade brought in");
    const Sql events(older.history, false);
    olderPlays = pragma(events, "SELECT count(*) FROM play_events");
    olderRemovals = pragma(events, "SELECT count(*) FROM queue_removals");
    olderPicks = pragma(events, "SELECT count(*) FROM radio_picks");
}

Changes Transfer::apply()
{
    changes = {};
    namedReplaced.clear();
    libraryChanges();
    stateChanges();
    historyChanges();
    return std::move(changes);
}

} // namespace

void Changes::carry(std::string_view kind, std::int64_t count)
{
    m_carried.try_emplace(std::string(kind)).first->second += count;
}

void Changes::keep(std::string_view kind, std::string name, std::int64_t count)
{
    auto &kept = m_kept[std::string(kind)];
    kept.count += count;
    if (name.size() > maxNameBytes) {
        auto end = maxNameBytes;
        while (end > 0 && (static_cast<unsigned char>(name[end]) & 0xC0) == 0x80) --end;
        name.resize(end);
        name += "...";
    }
    if (!name.empty() && kept.names.size() < maxNames) kept.names.push_back(std::move(name));
}

std::int64_t Changes::carried(std::string_view kind) const
{
    const auto found = m_carried.find(kind);
    return found == m_carried.end() ? 0 : found->second;
}

Json Changes::json() const
{
    Json carried = Json::object(), stays = Json::object();
    for (const auto &[kind, count] : m_carried) carried[kind] = count;
    for (const auto &[kind, kept] : m_kept) {
        stays[kind] = Json{{"count", kept.count}, {"names", kept.names}};
    }
    return Json{{"carried", std::move(carried)}, {"stays", std::move(stays)}};
}

std::string Changes::text() const
{
    const auto label = [](std::string kind) {
        std::ranges::replace(kind, '_', ' ');
        return kind;
    };
    std::string out = "Goes back to the older library:\n";
    if (m_carried.empty()) out += "  nothing has changed\n";
    for (const auto &[kind, count] : m_carried) out += std::format("  {}: {}\n", label(kind), count);
    if (m_kept.empty()) return out;
    out += "Stays in the archived newer library:\n";
    for (const auto &[kind, kept] : m_kept) {
        out += std::format("  {}: {}\n", label(kind), kept.count);
        if (kind == "replaced_files") out += "    Another file is in the place of these songs. If it holds the same song, let the newer library scan it first.\n";
        for (const auto &name : kept.names) out += std::format("    {}\n", name);
        if (!kept.names.empty() && std::cmp_less(kept.names.size(), kept.count))
            out += std::format("    and {} more\n", kept.count - static_cast<std::int64_t>(kept.names.size()));
    }
    return out;
}

Changes carryChanges(const OlderStores &older, const NewerStores &newer, const std::function<bool()> &stopped)
{
    Transfer transfer(older, newer, stopped);
    transfer.read();
    auto changes = transfer.apply();
    if (const auto left = transfer.apply(); !left.nothingCarried())
        fail(CoreErrorCode::Storage, "The updated copies differ from the newer library: " + nj::dumpJson(left.json()));
    return changes;
}

} // namespace LegacyReturn
