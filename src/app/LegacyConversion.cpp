#include "app/LegacyConversion.h"
#include <cassert>
#include <charconv>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/StorePathChecks.h"
#include "app/StoreGeneration.h"
#include "core/FileRatingObservation.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "core/ScanReadWitness.h"
#include "db/LegacyRating.h"
#include "db/AsyncStoreWorker.h"
#include "domain/Checkpoint.h"
#include "domain/CheckpointInventory.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/DomainCoordinator.h"
#include "domain/FilePlacementsSql.h"
#include "domain/HistoryRecords.h"
#include "ipc/IpcSocket.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/ScopeGuard.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/TagReader.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"


#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace LegacySource {
using Database = muzaiten::domain::detail::Database;

namespace {

using namespace muzaiten;
using namespace muzaiten::domain;
using namespace muzaiten::domain::detail;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;
namespace nj = muzaiten::native;
using enum RecordKind;

constexpr auto legacyKey = "org.muzaiten.legacy-source.v1";
constexpr auto queueKey = "org.muzaiten.recovery-queue.v1";
constexpr auto metadataBytes = 4 << 20;
constexpr auto queueBytes = 512 << 20; // Every place of a large library, several times over.
constexpr auto playbackWitnessName = ".legacy-playback.sqlite";
constexpr auto playbackWitnessStageName = ".legacy-playback.sqlite.stage";
constexpr auto playbackWitnessAppId = 1297763408; // MZLP

std::optional<ScanReadWitness> directMediaWitness(const std::string &path)
{
    const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof how));
    if (fd < 0) return {};
    struct stat info{};
    const auto witness = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    ::close(fd);
    return witness;
}

Value fields(std::initializer_list<std::pair<std::string_view, Value>> entries)
{
    auto value = object();
    for (const auto &[key, entry] : entries) setMember(value, key, decodeRecord(encodeRecord(entry)));
    return value;
}

Value number(RowId value)
{
    return value < 0 ? Value{Negative{static_cast<std::uint64_t>(-(value + 1))}}
                     : Value{static_cast<std::uint64_t>(value)};
}

Value nullableNumber(const Query &row, int col)
{
    return row.null(col) ? Value{} : number(row.integer(col));
}

Value yes(bool value) { return Value{value}; }
Value text(std::string_view value) { return stringValue(value); }
Value array(std::initializer_list<Value> values)
{
    Value::Array items;
    for (const auto &value : values) items.push_back(decodeRecord(encodeRecord(value)));
    return Value{std::move(items)};
}

std::string hex(const Digest &hash)
{
    return muzaiten::native::toHex(std::span<const std::uint8_t>(hash.data(), hash.size()));
}

std::string coordinate(std::string_view kind, RowId row)
{
    return std::string(kind) + ':' + std::to_string(row);
}

constexpr auto playlistMatchColumns = "source_text,query,candidates,external_id,added_at,modified_at,track_path";

std::string localPath(std::string_view value);

Value playlistMatch(std::string_view occurrence, std::string_view origin, const Query &row, int first)
{
    auto value = object();
    for (const auto &[offset, name] : {std::pair{0, "source_text"}, {1, "query"}, {3, "external_id"}})
        if (!row.null(first + offset)) setMember(value, name, text(row.text(first + offset)));
    for (const auto &[offset, name] : {std::pair{4, "added_at"}, {5, "modified_at"}})
        if (!row.null(first + offset)) setMember(value, name, number(row.integer(first + offset)));
    if (!row.null(first + 6)) {
        const auto rawPath = row.text(first + 6);
        const auto normalized = localPath(rawPath);
        if (!normalized.empty()) setMember(value, "path", text(normalized));
        else if (rawPath.starts_with("muzaiten-ext:") || rawPath.starts_with("ext:"))
            setMember(value, "media_uri", text(rawPath));
    }

    Value::Array candidates;
    if (const auto raw = row.text(first + 2); !raw.empty()) {
        if (raw.size() > CatalogueBatch::maxRecordBytes)
            fail(CoreErrorCode::ResourceRefused, "Legacy playlist candidates exceed the record limit");
        const auto parsed = muzaiten::native::parseJson(raw);
        if (!parsed || !parsed->is_array()) fail(CoreErrorCode::Rejected, "Invalid legacy playlist candidates");
        for (const auto &candidate : *parsed) {
            if (!candidate.is_string()) fail(CoreErrorCode::Rejected, "Invalid legacy playlist candidate path");
            candidates.push_back(text(candidate.get_ref<const std::string &>()));
        }
    }
    setMember(value, "candidates", Value{std::move(candidates)});
    auto body = fields({{"subject", text(occurrence)}, {"kind", text(legacyPlaylistMatchKind)},
        {"value", std::move(value)}, {"origin", text(origin)}, {"class", text("private")},
        {"method", text("native-bridge")}, {"at", number(0)}, {"attribution", object()}});
    const auto digest = valueDigest(body);
    TypeId identity{"evidence", {}};
    std::copy_n(digest.begin(), identity.uuid.size(), identity.uuid.begin());
    identity.uuid[6] = (identity.uuid[6] & 0x0f) | 0x80;
    identity.uuid[8] = (identity.uuid[8] & 0x3f) | 0x80;
    setMember(body, "id", text(identity.format()));
    return body;
}

std::string unavailable(std::string_view original)
{
    return "unavailable:" + hex(valueDigest(text(original)));
}

std::optional<std::string> parseCanonicalUuid(std::string_view input)
{
    if (input.size() >= 2 && input.front() == '{' && input.back() == '}') {
        input = input.substr(1, input.size() - 2);
    }
    std::string hex;
    hex.reserve(32);
    if (input.size() == 36) {
        for (size_t i = 0; i < 36; ++i) {
            const char c = input[i];
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (c != '-') return std::nullopt;
                continue;
            }
            if (c >= '0' && c <= '9') hex.push_back(c);
            else if (c >= 'a' && c <= 'f') hex.push_back(c);
            else if (c >= 'A' && c <= 'F') hex.push_back(static_cast<char>(c - 'A' + 'a'));
            else return std::nullopt;
        }
    } else if (input.size() == 32) {
        for (char c : input) {
            if (c >= '0' && c <= '9') hex.push_back(c);
            else if (c >= 'a' && c <= 'f') hex.push_back(c);
            else if (c >= 'A' && c <= 'F') hex.push_back(static_cast<char>(c - 'A' + 'a'));
            else return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    if (hex.find_first_not_of('0') == std::string::npos) return std::nullopt;
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4)
        + "-" + hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

bool isHex64CaseInsensitive(const std::string &value)
{
    if (value.size() != 64) return false;
    for (const unsigned char u : value) {
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F'))) return false;
    }
    return true;
}

std::int64_t parseInt64OrZero(std::string_view s)
{
    const std::string owned = muzaiten::native::trimUnicode(s);
    s = owned;
    if (s.empty()) return 0;
    std::int64_t out = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 10);
    return (ec == std::errc{} && ptr == s.data() + s.size()) ? out : 0;
}

double parseDoubleOrZero(std::string_view s)
{
    const std::string owned = muzaiten::native::trimUnicode(s);
    s = owned;
    if (s.empty()) return 0.0;
    double out = 0.0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return (ec == std::errc{} && ptr == s.data() + s.size()) ? out : 0.0;
}

std::string localPath(std::string_view value)
{
    if (!muzaiten::native::isValidUtf8(value) || value.find('\0') != std::string_view::npos) return {};
    std::string path(value);
    if (path.size() >= 5 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(path).substr(0, 5), "file:")) {
        std::string urlStr(value);
        // Accept file://localhost/... as equivalent to file:///...
        if (urlStr.size() >= 17 && muzaiten::native::equalsIgnoreCaseAscii(std::string_view(urlStr).substr(0, 17), "file://localhost/")) {
            urlStr = "file://" + urlStr.substr(16);
        }
        const auto decoded = muzaiten::native::localPathFromFileUrl(urlStr);
        if (!decoded) return {};
        path = *decoded;
    }
    if (!path.starts_with('/') || path.starts_with("//") || path.contains('\0')) return {};
    std::string cleaned = std::filesystem::path(path).lexically_normal().string();
    while (cleaned.size() > 1 && cleaned.back() == '/') cleaned.pop_back();
    return cleaned;
}

std::string locator(std::string_view path)
{
    return muzaiten::native::fileUrlFromLocalPath(path);
}

Json jsonObject(std::string_view bytes, std::size_t limit = metadataBytes)
{
    if (bytes.size() > limit) fail(CoreErrorCode::ResourceRefused, "Legacy JSON exceeds its record limit");
    const auto doc = muzaiten::native::parseJson(bytes);
    if (!doc || !doc->is_object()) fail(CoreErrorCode::Rejected, "Invalid legacy JSON object");
    return *doc;
}

Value providerEvidence(ByteView bytes)
{
    const auto raw = std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    if (raw.empty() || raw.size() > 16 * 1024 || !muzaiten::native::isValidUtf8(raw))
        fail(CoreErrorCode::Rejected, "Invalid imported History provider evidence");
    const auto reported = jsonObject(raw);
    std::ptrdiff_t keys = 0;
    bool quoted = false, escaped = false;
    for (const char byte : raw) {
        if (quoted) {
            if (escaped) escaped = false;
            else if (byte == '\\') escaped = true;
            else if (byte == '"') quoted = false;
        } else if (byte == '"') quoted = true;
        else if (byte == ':') ++keys;
        else if (byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t')
            fail(CoreErrorCode::Rejected, "Imported History provider evidence must be compact JSON");
    }
    if (static_cast<std::ptrdiff_t>(reported.size()) != keys || nj::getInt64(reported, "listened_at", 0) <= 0)
        fail(CoreErrorCode::Rejected, "Imported History provider evidence has invalid keys or timestamp");
    for (auto field = reported.begin(); field != reported.end(); ++field) {
        const auto &name = field.key();
        if (!oneOf(name, "listen_id|listened_at|inserted_at|recording_msid|artist_name|track_name|release_name|recording_mbid"))
            fail(CoreErrorCode::Rejected, "Unsupported imported History provider evidence field");
        const auto &value = field.value();
        if (!value.is_string() && !value.is_number() && !value.is_null())
            fail(CoreErrorCode::Rejected, "Unsupported imported History provider evidence value");
    }
    return Value{Bytes(bytes.begin(), bytes.end())};
}

RowId milliseconds(RowId seconds)
{
    if (seconds < 0 || seconds > std::numeric_limits<RowId>::max() / 1000)
        fail(CoreErrorCode::Rejected, "Invalid legacy History timestamp");
    return seconds * 1000;
}

RowId sqliteTime(std::string_view timestamp)
{
    if (timestamp.size() != 19 || timestamp[4] != '-' || timestamp[7] != '-'
        || timestamp[10] != ' ' || timestamp[13] != ':' || timestamp[16] != ':') {
        fail(CoreErrorCode::Rejected, "Invalid legacy SQLite timestamp");
    }
    const auto parseDigits = [&](size_t pos, size_t len) -> int {
        int val = 0;
        for (size_t i = 0; i < len; ++i) {
            const char c = timestamp[pos + i];
            if (c < '0' || c > '9') fail(CoreErrorCode::Rejected, "Invalid legacy SQLite timestamp");
            val = val * 10 + (c - '0');
        }
        return val;
    };
    const int year = parseDigits(0, 4);
    const int month = parseDigits(5, 2);
    const int day = parseDigits(8, 2);
    const int hour = parseDigits(11, 2);
    const int minute = parseDigits(14, 2);
    const int second = parseDigits(17, 2);
    if (month < 1 || month > 12 || hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) {
        fail(CoreErrorCode::Rejected, "Invalid legacy SQLite timestamp");
    }
    static constexpr int kDaysInMonth[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    const int maxDay = kDaysInMonth[month - 1] + (month == 2 && leap ? 1 : 0);
    if (day < 1 || day > maxDay) {
        fail(CoreErrorCode::Rejected, "Invalid legacy SQLite timestamp");
    }
    struct tm t{};
    t.tm_year = year - 1900;
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = second;
    const std::time_t secs = ::timegm(&t);
    return static_cast<RowId>(secs) * 1000;
}

void verifyClosure(const Database &db, const PortableStop &stop)
{
    sqlite3_limit(db.get(), SQLITE_LIMIT_LENGTH, 8 << 20);
    sqlite3_progress_handler(db.get(), 1000, [](void *context) {
        const auto &cancelled = *static_cast<const PortableStop *>(context);
        return cancelled && cancelled() ? 1 : 0;
    }, const_cast<PortableStop *>(&stop));
    if (Query(db, "PRAGMA foreign_key_check").next())
        fail(CoreErrorCode::Rejected, "Legacy store has an orphaned SQLite relation");
}

std::optional<RowId> rating(const Query &row, int col)
{
    if (row.null(col)) return {};
    const auto score = row.integer(col);
    if (score < 0 || score > 100) fail(CoreErrorCode::Rejected, "Invalid legacy rating score");
    return score;
}

std::string mediaDigest(const Database &registry, const LegacyPreparation &request, const PortableStop &stop, bool verify)
{
    Sha256 hash;
    Query witnesses(registry, R"(SELECT path,device,inode,bytes,mtime,mtime_ns,ctime,ctime_ns
        FROM media_witness WHERE cut=?1 ORDER BY path)", request.operation);
    while (witnesses.next()) {
        checkCancelled(stop);
        const auto path = std::string(witnesses.text(0));
        const auto stamp = fields({{"path", text(path)}, {"device", text(witnesses.text(1))},
            {"inode", text(witnesses.text(2))}, {"bytes", number(witnesses.integer(3))},
            {"mtime", number(witnesses.integer(4))}, {"mtime_ns", nullableNumber(witnesses, 5)},
            {"ctime", number(witnesses.integer(6))}, {"ctime_ns", number(witnesses.integer(7))}});
        hash.add(encodeRecord(stamp));
        if (!verify) continue;
        if (request.mediaRoot.empty() || !StorePaths::within(path, request.mediaRoot))
            fail(CoreErrorCode::UnsafePath, "A recorded media observation is outside its reviewed root");
        const auto current = directMediaWitness(path);
        if (!current
            || !muzaiten::fs_identity::deviceStringsMatchPersisted(witnesses.text(1), std::to_string(current->device))
            || std::to_string(current->inode) != witnesses.text(2) ||
            current->signature.size != witnesses.integer(3) ||
            current->signature.mtimeSeconds != witnesses.integer(4) ||
            current->signature.mtimeNanoseconds != witnesses.integer(5) ||
            current->ctimeSeconds != witnesses.integer(6) || current->ctimeNanoseconds != witnesses.integer(7))
            fail(CoreErrorCode::StaleRevision, "An observed media file changed after preparation");
    }
    return hex(hash.finish());
}

// Private files of a conversion grow with the captured databases. The factor
// leaves ample room above what dense rows need, so that a limit only stops a
// runaway conversion. Free space is the caller's concern.
std::uint64_t growingLimit(const Capture &source, std::uint64_t floor)
{
    const auto captured = nj::getInt64(source.preview(), "copy_bytes", 0);
    return std::max(floor, 16 * static_cast<std::uint64_t>(std::max<std::int64_t>(captured, 0)));
}

class Assignments {
public:
    Assignments(const std::filesystem::path &root, const std::filesystem::path &scratch, std::uint64_t limit)
        : db(open(root, scratch))
    {
        const auto pages = std::to_string(limit / static_cast<std::uint64_t>(pragma(db, "PRAGMA page_size")));
        db.exec(("PRAGMA max_page_count=" + pages + "; PRAGMA temp.max_page_count=" + pages).c_str());
        db.exec(R"sql(
            PRAGMA cache_size=-8192; PRAGMA temp_store=FILE; PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL;
            CREATE TABLE IF NOT EXISTS legacy_source(singleton INTEGER PRIMARY KEY CHECK(singleton=1), identity TEXT NOT NULL);
            CREATE TABLE IF NOT EXISTS preparation(operation TEXT PRIMARY KEY, digest TEXT NOT NULL,
                media_root TEXT NOT NULL) WITHOUT ROWID;
            CREATE TABLE IF NOT EXISTS assigned(kind TEXT NOT NULL, coordinate TEXT NOT NULL,
                id TEXT NOT NULL UNIQUE, PRIMARY KEY(kind,coordinate)) WITHOUT ROWID;
            CREATE TABLE IF NOT EXISTS media_witness(cut TEXT NOT NULL,path TEXT NOT NULL,
                device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,
                mtime_ns INTEGER,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,
                PRIMARY KEY(cut,path)) WITHOUT ROWID;
            CREATE TEMP TABLE sources(path TEXT NOT NULL PRIMARY KEY, recording TEXT NOT NULL, file TEXT NOT NULL) WITHOUT ROWID;
            CREATE TEMP TABLE heads(path TEXT NOT NULL, id TEXT NOT NULL, score INTEGER,
                PRIMARY KEY(path,id)) WITHOUT ROWID;
            CREATE TEMP TABLE previous(path TEXT NOT NULL PRIMARY KEY, id TEXT NOT NULL, score INTEGER) WITHOUT ROWID;
            CREATE TEMP TABLE snapshots(path TEXT NOT NULL PRIMARY KEY, score INTEGER) WITHOUT ROWID;
            CREATE TEMP TABLE pending(path TEXT NOT NULL PRIMARY KEY, score INTEGER NOT NULL, status TEXT NOT NULL) WITHOUT ROWID;
            CREATE TEMP TABLE seen(kind TEXT NOT NULL, coord TEXT NOT NULL, PRIMARY KEY(kind,coord)) WITHOUT ROWID;
        )sql");
    }

    void bind(const LegacyPreparation &request)
    {
        Query selected(db, "SELECT identity FROM legacy_source WHERE singleton=1");
        if (selected.next() && selected.text(0) != request.sourceIdentity)
            fail(CoreErrorCode::WrongOwner, "Workspace lineage belongs to a different legacy profile");
        write(db, "INSERT OR IGNORE INTO legacy_source VALUES(1,?1)", request.sourceIdentity);
        Query previous(db, "SELECT digest,media_root FROM preparation WHERE operation=?1", request.operation);
        if (previous.next() && (previous.text(0) != request.sourceDigest || previous.text(1) != request.mediaRoot))
            fail(CoreErrorCode::WrongOwner, "Legacy preparation operation belongs to another cut or media root");
        write(db, "INSERT OR IGNORE INTO preparation VALUES(?1,?2,?3)", request.operation,
            request.sourceDigest, request.mediaRoot);
    }

    std::string id(std::string_view kind, std::string_view key) const
    {
        Query held(db, "SELECT id FROM assigned WHERE kind=?1 AND coordinate=?2", kind, key);
        if (held.next()) return std::string(held.text(0));
        auto fresh = TypeId::mint(kind).format();
        write(db, "INSERT INTO assigned VALUES(?1,?2,?3)", kind, key, fresh);
        return fresh;
    }

    bool assigned(std::string_view kind, std::string_view key) const
    {
        return Query(db, "SELECT 1 FROM assigned WHERE kind=?1 AND coordinate=?2", kind, key).next();
    }

    Database db;

private:
    static Database open(const std::filesystem::path &root, const std::filesystem::path &scratch)
    {
        const auto file = root / ".legacy-lineage.sqlite";
        const std::string name = file.string();
        const auto scope = StorePaths::resolvedPath(root.string());
        StorePaths::checkDatabase(name, scope, true);
        for (const auto *suffix : {"", "-journal", "-wal", "-shm"}) {
            const auto info = StorePaths::privateFile(file.native() + suffix);
            if (info && (info->st_mode & 077)) fail(CoreErrorCode::UnsafePath, "Legacy lineage files must be private");
        }
        std::error_code existsEc;
        if (!std::filesystem::exists(file, existsEc)) {
            const auto pending = scratch / "lineage.sqlite";
            const int freshFd = ::open(pending.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (freshFd < 0 || ::fchmod(freshFd, 0600) != 0) {
                if (freshFd >= 0) ::close(freshFd);
                fail(CoreErrorCode::UnsafePath, "Cannot create private legacy lineage registry");
            }
            ::close(freshFd);
            {
                Database initial(pending, true);
                initial.exec(R"(PRAGMA page_size=4096; PRAGMA journal_mode=DELETE;
                    PRAGMA synchronous=FULL; PRAGMA application_id=1297763394)");
            }
            if (::renameat2(AT_FDCWD, pending.c_str(), AT_FDCWD, file.c_str(), RENAME_NOREPLACE) != 0)
                fail(CoreErrorCode::UnsafePath, "Cannot publish private legacy lineage registry");
        }
        Database registry(file, true);
        constexpr auto applicationId = 1297763394; // MZLB
        if (pragma(registry, "PRAGMA application_id") != applicationId)
            fail(CoreErrorCode::WrongOwner, "Existing file is not a legacy preparation registry");
        return registry;
    }
};

Database readLineage(const LegacyPreparation &request)
{
    const auto file = request.workspace / ".legacy-lineage.sqlite";
    StorePaths::checkDatabase(file.string(), request.workspace, true);
    const auto info = StorePaths::privateFile(file);
    if (!info || (info->st_mode & 077))
        fail(CoreErrorCode::WrongOwner, "The private lineage registry is unavailable");
    return Database(file, false);
}

std::string requiredAssignment(const Database &registry, std::string_view kind, std::string_view key)
{
    Query assigned(registry, "SELECT id FROM assigned WHERE kind=?1 AND coordinate=?2", kind, key);
    if (!assigned.next() || TypeId::parse(assigned.text(0)).prefix != kind)
        fail(CoreErrorCode::WrongOwner, "Legacy playlist recovery is missing a valid lineage assignment");
    return std::string(assigned.text(0));
}

struct HoldingIds {
    std::string recording, file;
};

class Converter {
public:
    Converter(const Capture &capture, const LegacyPreparation &command, const CaptureOptions &options)
        : source(capture), request(command), stop(options.stopped), advanced(options.advanced),
          assignments(command.workspace, native(capture, Store::Library).parent_path(),
              growingLimit(capture, 512ULL << 20)),
          library(native(capture, Store::Library), false), playlists(native(capture, Store::Playlists), false),
          history(native(capture, Store::History), false), state(native(capture, Store::State), false)
    {
        for (const auto *db : {&library, &playlists, &history, &state}) verifyClosure(*db, stop);
        sqlite3_limit(state.get(), SQLITE_LIMIT_LENGTH, queueBytes);
        if (Query(playlists, R"(SELECT 1 FROM playlist_items p WHERE NOT EXISTS(
                SELECT 1 FROM playlists l WHERE l.id=p.playlist_id))").next() ||
            Query(history, R"(SELECT 1 FROM listen_deliveries d WHERE NOT EXISTS(
                SELECT 1 FROM listens l WHERE l.id=d.listen_id))").next())
            fail(CoreErrorCode::Rejected, "Legacy store has a relation without its owning row");
        if (!request.mediaRoot.empty() && !Query(library,
                "SELECT 1 FROM scan_roots WHERE path=?1 AND library_enabled=1", request.mediaRoot).next())
            fail(CoreErrorCode::UnsafePath, "Media root is not an admitted legacy library root");
        if (!request.mediaRoot.empty()) mediaRoots.emplace_back(request.mediaRoot);
        if (request.unattended) {
            Query roots(library, "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY id");
            while (roots.next()) {
                const auto root = localPath(roots.text(0));
                std::error_code absent;
                if (!root.empty() && std::filesystem::is_directory(root, absent)) mediaRoots.emplace_back(root);
            }
        }
    }

    LegacyPreparedRecords run();
    void trackRows();
    void aggregateFacts();
    void genreSettings();
    void ratings();
    void playlistRows();
    void queueRows();
    void historyRows();
    void playEvents();
    void deliveryRows();

private:
    static std::filesystem::path native(const Capture &source, Store store)
    {
        return StorePaths::absolute(source.path(store));
    }

    std::string id(std::string_view kind, std::string_view key) const
    {
        return assignments.id(kind, key);
    }

    void emitRecord(RecordKind kind, const Value &value)
    {
        checkCancelled(stop);
        try {
            checkRecordShape(kind, value, Carrier::Mlb, ValueProfile::Muzaiten);
            checkSemanticRecord(kind, value);
        } catch (const CodecError &error) {
            fail(CoreErrorCode::Rejected, "Legacy " + std::string(recordName(kind)) + " " +
                std::string(textMember(value, "kind")) + " does not match its record shape (" + error.what() + ')');
        }
        visitor->record(Carrier::Mlb, kind, value, {});
    }

    std::string entity(RecordKind kind, std::string_view key, Value body, bool byContent = false)
    {
        const auto identity = byContent ? id(recordName(kind), std::string(key) + ':' + hex(valueDigest(body)))
                                        : id(recordName(kind), key);
        setMember(body, "id", text(identity));
        emitRecord(kind, body);
        return identity;
    }

    void evidence(std::string_view subject, std::string_view kind, Value value, RowId at = 0)
    {
        auto body = fields({{"subject", text(subject)}, {"kind", text(kind)}, {"value", std::move(value)},
            {"origin", text(origin)}, {"class", text("private")}, {"method", text("native-bridge")},
            {"at", number(at)}, {"attribution", object()}});
        entity(Evidence, kind, std::move(body), true);
    }

    void extension(std::string_view kind, Value value)
    {
        emitRecord(Ext, fields({{"kind", text(kind)}, {"class", text("private")}, {"value", std::move(value)}}));
    }

    std::string annotation(std::string_view subject, std::string_view kind, std::string_view key,
        RowId at, Value value, const std::string &parent = {}, bool edit = false)
    {
        auto body = fields({{"listener", text(listener)}, {"subject", text(subject)}, {"kind", text(kind)},
            {"at", number(at)}, {"origin", text(origin)}, {"state", text(get<std::monostate>(&value) ? "cleared" : "set")},
            {"supersedes", parent.empty() ? array({}) : array({text(parent)})}});
        if (!get<std::monostate>(&value)) setMember(body, "value", std::move(value));
        if (kind.starts_with("org.muzaiten.")) setMember(body, "class", text("personal"));
        if (edit) setMember(body, "edit", text(id("edit", key)));
        return entity(Annotation, key, std::move(body), true);
    }

    void link(std::string_view from, std::string_view to, std::string_view relation, std::string_view stateValue)
    {
        entity(Link, relation, fields({{"from", text(from)}, {"to", text(to)}, {"relation", text(relation)},
            {"state", text(stateValue)}, {"at", number(0)}, {"origin", text(origin)}, {"supersedes", array({})},
            {"rule", text("org.muzaiten.legacy-bridge/1")}}), true);
    }

    // One captured row of the tables whose rows are carried one by one.
    void step() const
    {
        checkCancelled(stop);
        if (advanced) advanced(1);
    }

    bool readableMedia(const std::filesystem::path &path) const
    {
        return std::ranges::any_of(mediaRoots, [&](const std::filesystem::path &root) {
            return path != root && StorePaths::within(path, root);
        });
    }

    HoldingIds lookup(std::string_view path) const
    {
        Query found(assignments.db, "SELECT recording,file FROM sources WHERE path=?1", path);
        return found.next() ? HoldingIds{std::string(found.text(0)), std::string(found.text(1))} : HoldingIds{};
    }

    std::string heldSubject(std::string_view original)
    {
        auto path = localPath(original);
        if (path.empty()) path = unavailable(original);
        auto found = lookup(path);
        if (!found.recording.empty()) return found.recording;
        const auto recording = entity(Recording, path, fields({{"title", text("Unavailable legacy recording")}}));
        write(assignments.db, "INSERT INTO sources VALUES(?1,?2,'')", path, recording);
        const auto reference = localPath(original);
        note("orphaned_recording", reference.empty() ? recording : reference);
        return recording;
    }

    void note(std::string reason, std::string_view original)
    {
        const std::string key = reason;
        counts[key] = nj::getInt64(counts, key, 0) + 1;
        if (examples.size() < 64)
            examples.push_back(Json{{"reason", key},
                {"reference", std::string(original.data(), std::min<std::size_t>(original.size(), 4096))}});
    }

    void once(std::string_view kind, std::string_view key)
    {
        write(assignments.db, "INSERT OR IGNORE INTO seen VALUES(?1,?2)", kind, key);
        if (!sqlite3_changes(assignments.db.get())) fail(CoreErrorCode::Rejected, "Conflicting equivalent legacy coordinates");
    }

    Value occurrence(std::string_view key, std::string_view original, Value display,
        std::string_view status, Value details);
    void queue(const Json &body, const Json &cursor, std::string_view role, std::ptrdiff_t ordinal = 0);
    void recoveredEvent(std::string_view kind, std::string_view key, RowId sequence, const Json &body);

    const Capture &source;
    const LegacyPreparation &request;
    const PortableStop &stop;
    const std::function<void(std::uint64_t)> &advanced;
    std::vector<std::filesystem::path> mediaRoots;
    Assignments assignments;
    const Database library, playlists, history, state;
    RecordVisitor *visitor = nullptr;
    std::string origin, listener;
    Json counts = Json::object();
    Json examples = Json::array();
    Json routes = Json::array();
};

LegacyPreparedRecords Converter::run()
{
    Transaction registry(assignments.db);
    assignments.bind(request);
    write(assignments.db, "DELETE FROM media_witness WHERE cut=?1", request.operation);
    origin = id("origin", "legacy");
    listener = id("listener", "legacy-owner");
    const auto generation = id("generation", request.sourceDigest);
    const auto scratch = StorePaths::absolute(source.path(Store::Library)).parent_path() / "conversion.sqlite";
    const int stageFd = ::open(scratch.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (stageFd < 0 || ::fchmod(stageFd, 0600) != 0) {
        if (stageFd >= 0) ::close(stageFd);
        fail(CoreErrorCode::UnsafePath, "Cannot create the private conversion stage");
    }
    ::close(stageFd);
    auto stage = std::make_unique<PortableStage>([&](RecordVisitor &sink) {
        visitor = &sink;
        sink.begin(Carrier::Mlb);
        emitRecord(Header, fields({{"format", text("mlb")}, {"draft", number(6)}, {"version", number(1)},
            {"origin", text(origin)}, {"generation", text(generation)}, {"profile", text("private")},
            {"inventory", fields({{"listeners", array({text(listener)})}, {"collections", array({})},
                {"histories", array({})}, {"playlists", array({})}})},
            {"coverage", fields({{"current_state", text("partial")}, {"causal_history", text("partial")}})},
            {"omissions", array({fields({{"kind", text("other")}})})}}));
        trackRows();
        ratings();
        aggregateFacts();
        genreSettings();
        historyRows();
        playEvents();
        deliveryRows();
        playlistRows();
        queueRows();
        sink.finish(valueDigest(text(request.sourceDigest)));
        visitor = nullptr;
    }, growingLimit(source, CheckpointLimits{}.scratchBytes), scratch);
    const auto media = mediaDigest(assignments.db, request, stop, false);
    registry.commit();
    std::vector<std::string> enabledRoots;
    Query roots(library, "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path");
    while (roots.next())
        if (auto path = localPath(roots.text(0)); !path.empty()) enabledRoots.push_back(std::move(path));
    return {std::move(stage), listener, origin, std::move(enabledRoots), Json{
        {"source", source.preview()},
        {"source_generation", generation},
        {"reasons", counts},
        {"examples", examples},
        {"delivery", routes},
        {"media_witness_digest", media},
        {"retained_unresolved", Json{
            {"album_ratings", static_cast<int64_t>(pragma(library, "SELECT count(*) FROM user_album_ratings"))},
            {"playcount_baselines", static_cast<int64_t>(pragma(history, "SELECT count(*) FROM playcount_baselines"))},
        }},
        {"mpd_catalogue", "Omitted rebuildable catalogue. Published and unpublished rows remain separate in the source counts."},
    }};
}

void Converter::trackRows()
{
    Query rows(library, R"(SELECT t.path,t.title,t.filename,t.duration_ms,t.file_size,t.file_mtime,
        t.codec,t.musicbrainz_recording_id,t.rating_0_100,t.rating_source,t.missing,
        t.artist_name,t.album_title,t.id,t.album_artist_name,t.date,t.original_date,
        t.musicbrainz_release_id,t.musicbrainz_track_id,a.musicbrainz_release_group_id,t.scan_error,
        t.metadata_scanned,t.track_number,t.disc_number,t.sample_rate_hz,t.bitrate_kbps,t.channels,t.bit_depth,
        m.format,m.raw_size,m.data
        FROM tracks t LEFT JOIN albums a ON a.id=t.album_id
        LEFT JOIN track_metadata m ON m.track_id=t.id ORDER BY t.id)");
    while (rows.next()) {
        step();
        const auto path = localPath(rows.text(0));
        if (path.empty()) {
            note("non_local_track", coordinate("track", rows.integer(13)));
            continue;
        }
        once("track", path);
        auto recordingBody = fields({{"title", text(rows.text(1).empty() ? rows.text(2) : rows.text(1))}});
        if (rows.integer(3) > 0) setMember(recordingBody, "duration_ms", number(rows.integer(3)));
        const auto recording = entity(Recording, path, std::move(recordingBody));
        const auto file = entity(File, path, fields({{"locator", text(locator(path))},
            {"size", number(rows.integer(4))}, {"mtime", number(rows.integer(5))},
            {"format", fields({{"org.muzaiten.codec", text(rows.text(6).empty() ? "unknown" : rows.text(6))}})}}));
        write(assignments.db, "INSERT INTO sources VALUES(?1,?2,?3)", path, recording, file);
        link(file, recording, "file-of", "accepted");
        if (!rows.text(7).empty()) {
            const auto claimed = std::string(rows.text(7));
            evidence(recording, "org.muzaiten.stated-recording-key/1", text(claimed));
            if (const auto uuid = parseCanonicalUuid(claimed))
                link(recording, "musicbrainz-recording:" + *uuid, "identified-by", "candidate");
        }
        auto columns = fields({{"path", text(path)}, {"missing", number(rows.integer(10))},
            {"rating_0_100", nullableNumber(rows, 8)}});
        for (const auto &[col, key] : {std::pair{1, "title"}, {6, "codec"}, {7, "musicbrainz_recording_id"},
                {9, "rating_source"}, {11, "artist_name"}, {12, "album_title"}, {14, "album_artist_name"},
                {15, "date"}, {16, "original_date"}, {17, "musicbrainz_release_id"},
                {18, "musicbrainz_track_id"}, {19, "musicbrainz_release_group_id"}, {20, "scan_error"}})
            if (!rows.null(col)) setMember(columns, key, text(rows.text(col)));
        for (const auto &[col, key] : {std::pair{3, "duration_ms"}, {4, "file_size"}, {5, "file_mtime"},
                {21, "metadata_scanned"}, {22, "track_number"}, {23, "disc_number"}, {24, "sample_rate_hz"},
                {25, "bitrate_kbps"}, {26, "channels"}, {27, "bit_depth"}})
            if (!rows.null(col)) setMember(columns, key, number(rows.integer(col)));
        Value::Array genres, media;
        if (!rows.null(30) && rows.integer(28) == 1) {
            const auto bytes = rows.bytes(30);
            const auto decoded = MetadataBlob::decodeChecked(bytes, rows.integer(29), metadataBytes);
            if (decoded) {
                for (const auto &[k, vals] : decoded->tags) {
                    if (muzaiten::native::equalsIgnoreCaseAscii(k, "GENRE"))
                        for (const auto &tag : vals) genres.push_back(text(tag));
                    if (muzaiten::native::equalsIgnoreCaseAscii(k, "MEDIA"))
                        for (const auto &tag : vals) media.push_back(text(tag));
                }
            } else note("tag_archive_unavailable", path);
        }
        if (genres.empty()) {
            Query stored(library, "SELECT genre FROM track_genres WHERE track_id=?1 ORDER BY genre_folded", rows.integer(13));
            while (stored.next()) genres.push_back(text(stored.text(0)));
        }
        if (!genres.empty()) setMember(columns, "genre_tags", Value{std::move(genres)});
        if (!media.empty()) setMember(columns, "media_tags", Value{std::move(media)});
        evidence(recording, "org.muzaiten.library-row/1",
            fields({{"table", text("library.tracks")}, {"columns", std::move(columns)}}));
    }
}

void Converter::aggregateFacts()
{
    Query albums(library, R"(SELECT album_artist_name,album_title,rating_0_100,updated_at
        FROM user_album_ratings ORDER BY album_artist_name,album_title)");
    while (albums.next()) {
        (void)rating(albums, 2);
        evidence(listener, legacyAlbumRatingKind,
            fields({{"album_artist", text(albums.text(0))}, {"album", text(albums.text(1))},
                {"rating", nullableNumber(albums, 2)}, {"updated_at", text(albums.text(3))}}),
            sqliteTime(albums.text(3)));
    }
    Query baselines(history, R"(SELECT source,artist,title,mb_recording_id,matched_track_path,count,synced_at
        FROM playcount_baselines ORDER BY source,artist,title)");
    std::string previousProvider, aggregateLineage;
    while (baselines.next()) {
        const auto provider = std::string(baselines.text(0));
        if (aggregateLineage.empty() || provider != previousProvider) {
            aggregateLineage = entity(History, "legacy-aggregate:" + provider,
                fields({{"listener", text(listener)}, {"kind", text("imported")}}));
            previousProvider = provider;
        }
        const auto at = milliseconds(baselines.integer(6));
        if (baselines.integer(5) < 0) fail(CoreErrorCode::Rejected, "Negative legacy aggregate play count");
        auto count = fields({{"source", text(provider)}, {"artist", text(baselines.text(1))},
            {"title", text(baselines.text(2))}, {"count", number(baselines.integer(5))}, {"synced_at", number(at)}});
        if (!baselines.null(3)) setMember(count, "recording_mbid", text(baselines.text(3)));
        evidence(aggregateLineage, "aggregate-count/1", std::move(count), at);
        const auto path = localPath(baselines.text(4));
        auto fact = fields({{"provider", text(baselines.text(0))}, {"artist", text(baselines.text(1))},
            {"title", text(baselines.text(2))}, {"count", number(baselines.integer(5))},
            {"synced_at", number(baselines.integer(6))}});
        if (!path.empty()) setMember(fact, "matched_path", text(path));
        if (!baselines.null(3)) setMember(fact, "stated_recording_key", text(baselines.text(3)));
        evidence(listener, legacyPlaycountKind, std::move(fact), at);
    }
}

void Converter::genreSettings()
{
    Value::Array aliases, ignored;
    Query rules(library, "SELECT alias_folded,canonical_folded FROM genre_aliases ORDER BY alias_folded");
    while (rules.next()) {
        if (aliases.size() == 1024) fail(CoreErrorCode::ResourceRefused, "Too many legacy genre aliases");
        aliases.push_back(array({text(rules.text(0)), text(rules.text(1))}));
    }
    Query skips(library, "SELECT genre_folded FROM radio_ignored_genres ORDER BY genre_folded");
    while (skips.next()) {
        if (ignored.size() == 1024) fail(CoreErrorCode::ResourceRefused, "Too many legacy ignored genres");
        ignored.push_back(text(skips.text(0)));
    }
    if (!aliases.empty() || !ignored.empty())
        extension(checkpointGenreSettingsKind, fields({{"aliases", Value{std::move(aliases)}},
            {"ignored", Value{std::move(ignored)}}}));
}

void Converter::ratings()
{
    Query events(history, R"(SELECT id,track_path,occurred_at,old_user_rating,old_effective_rating,new_rating,
        source_surface,playing_track_path,playing_source,radio_active FROM rating_events ORDER BY id)");
    while (events.next()) {
        step();
        const auto raw = events.text(1);
        const auto subject = heldSubject(raw);
        const auto native = localPath(raw);
        const auto path = native.empty() ? unavailable(raw) : native;
        const auto score = rating(events, 5);
        const auto old = rating(events, 3);
        const auto at = milliseconds(events.integer(2));
        const auto key = coordinate("rating-event", events.integer(0));
        Query previous(assignments.db, "SELECT id,score FROM previous WHERE path=?1", path);
        const auto parent = previous.next() && rating(previous, 1) == old ? std::string(previous.text(0)) : "";
        const auto revision = annotation(subject, "rating/1", key, at, nullableNumber(events, 5), parent, true);
        if (!parent.empty()) write(assignments.db, "DELETE FROM heads WHERE path=?1 AND id=?2", path, parent);
        write(assignments.db, "INSERT INTO heads VALUES(?1,?2,?3)", path, revision, score);
        write(assignments.db, "INSERT INTO previous VALUES(?1,?2,?3) ON CONFLICT(path) DO UPDATE SET id=excluded.id,score=excluded.score",
            path, revision, score);
        auto context = fields({{"old_explicit", nullableNumber(events, 3)}, {"old_effective", nullableNumber(events, 4)},
            {"surface", text(events.text(6))}, {"radio", yes(events.integer(9) != 0)}});
        if (!events.null(8)) setMember(context, "playing_source", text(events.text(8)));
        evidence(revision, "rating-context/1", std::move(context), at);
        if (!events.null(7))
            evidence(revision, "org.muzaiten.legacy-rating-event/1",
                fields({{"row", number(events.integer(0))}, {"playing_path", text(localPath(events.text(7)))}}), at);
    }

    Query snapshots(library, "SELECT track_path,rating_0_100,updated_at FROM user_track_ratings ORDER BY track_path");
    while (snapshots.next()) {
        step();
        const auto raw = snapshots.text(0);
        const auto native = localPath(raw);
        const auto path = native.empty() ? unavailable(raw) : native;
        const auto subject = heldSubject(raw);
        once("rating-snapshot", path);
        const auto score = rating(snapshots, 1);
        write(assignments.db, "INSERT INTO snapshots VALUES(?1,?2)", path, score);
        const auto at = sqliteTime(snapshots.text(2));
        if (score && !Query(assignments.db, "SELECT 1 FROM heads WHERE path=?1 AND score=?2", path, score).next()) {
            if (Query(assignments.db, "SELECT 1 FROM heads WHERE path=?1", path).next()) note("snapshot_disagrees", path);
            const auto revision = annotation(subject, "rating/1", "snapshot:" + path, at, number(*score));
            write(assignments.db, "INSERT INTO heads VALUES(?1,?2,?3)", path, revision, score);
        }
        evidence(subject, "org.muzaiten.legacy-rating-snapshot/1",
            fields({{"path", text(native)}, {"score", nullableNumber(snapshots, 1)}}), at);
    }

    Query pending(library, "SELECT track_path,rating_0_100,status,updated_at FROM pending_track_rating_writes ORDER BY track_path");
    while (pending.next()) {
        const auto raw = pending.text(0);
        const auto native = localPath(raw);
        const auto path = native.empty() ? unavailable(raw) : native;
        const auto subject = heldSubject(raw);
        once("pending-rating", path);
        const auto score = rating(pending, 1);
        if (!score) fail(CoreErrorCode::Rejected, "Legacy pending mirror has no rating");
        write(assignments.db, "INSERT INTO pending VALUES(?1,?2,?3)", path, *score, pending.text(2));
        evidence(subject, "org.muzaiten.legacy-pending-rating/1",
            fields({{"path", text(native)}, {"score", number(*score)}, {"status", text(pending.text(2))}}),
            sqliteTime(pending.text(3)));
        if (!Query(assignments.db, "SELECT 1 FROM snapshots WHERE path=?1 AND score=?2", path, *score).next())
            note("pending_disagrees", path);
    }

    Query flags(library, "SELECT track_path,never_radio,no_learn,updated_at FROM user_track_flags ORDER BY track_path");
    while (flags.next()) {
        const auto subject = heldSubject(flags.text(0));
        once("flags", subject);
        const auto at = sqliteTime(flags.text(3));
        annotation(subject, "org.muzaiten.never-radio/1", "no-radio:" + subject, at, yes(flags.integer(1) != 0));
        annotation(subject, "org.muzaiten.no-learn/1", "no-learn:" + subject, at, yes(flags.integer(2) != 0));
    }
    if (Query(library, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='content_group_pins'").next()) {
        Query pins(library, "SELECT content_group_id,pinned_path,updated_at FROM content_group_pins ORDER BY content_group_id");
        while (pins.next()) {
            const auto file = lookup(localPath(pins.text(1))).file;
            if (file.empty()) { note("content_pin_without_file", pins.text(1)); continue; }
            annotation(file, "org.muzaiten.content-pin/1", coordinate("pin", pins.integer(0)),
                sqliteTime(pins.text(2)), yes(true));
        }
    }

    Query tracks(library, R"(SELECT t.path,t.rating_0_100,t.rating_source,t.file_size,t.file_mtime,t.scan_error,
        m.raw_size, m.data, u.rating_0_100, p.status, CAST(strftime('%s',t.scanned_at) AS INTEGER)
        FROM tracks t LEFT JOIN track_metadata m ON m.track_id=t.id
        LEFT JOIN user_track_ratings u ON u.track_path=t.path
        LEFT JOIN pending_track_rating_writes p ON p.track_path=t.path ORDER BY t.id)");
    while (tracks.next()) {
        step();
        const auto path = localPath(tracks.text(0));
        const auto held = lookup(path);
        if (held.file.empty()) continue;
        const auto scanned = rating(tracks, 1);
        Query current(assignments.db, "SELECT score FROM snapshots WHERE path=?1", path);
        const auto score = current.next() ? rating(current, 0) : std::nullopt;
        Query mirror(assignments.db, "SELECT status FROM pending WHERE path=?1", path);
        const bool hasMirror = mirror.next();
        const auto nativeUser = rating(tracks, 8);
        const auto legacy = LegacyRating::effective(static_cast<int>(scanned.value_or(Rating::unset)),
            nativeUser.has_value(), static_cast<int>(nativeUser.value_or(Rating::unset)),
            tracks.text(9));
        Query heads(assignments.db, "SELECT count(*), min(score), count(score) FROM heads WHERE path=?1", path);
        heads.next();
        const auto headCount = heads.integer(0);
        if (headCount > 1) note("competing_rating_heads", path);
        if (headCount && heads.integer(2) == headCount && !score) note("absent_snapshot_unexplained", path);
        auto disposition = fields({{"path", text(path)}, {"scanned", scanned ? number(*scanned) : Value{}},
            {"legacy_effective", legacy >= 0 ? number(legacy) : Value{}}});

        MetadataBlob::FullMetadata metadata;
        bool observed = false;
        // Whether the tag comes from the bytes that the scan had read.
        bool scannedBytes = true;
        if (!tracks.null(7)) {
            const auto raw = tracks.bytes(7);
            if (raw.size() > metadataBytes)
                fail(CoreErrorCode::ResourceRefused, "Legacy tag archive exceeds its record limit");
            auto archive = MetadataBlob::decodeChecked(raw, tracks.integer(6), metadataBytes);
            if (archive) { metadata = std::move(*archive); observed = metadata.rawRatingFields; }
        }
        if (!observed && (scanned || headCount || hasMirror) && tracks.text(5).empty() && readableMedia(path)) {
            const auto stamp = scanPathWitness(path);
            if (stamp && stamp->signature.size > 0 && stamp->signature.size == tracks.integer(3)
                && stamp->signature.mtimeSeconds == tracks.integer(4)) {
                Track track;
                const auto verified = TagReader().readObserved(path, stamp->signature, track, metadata, true);
                if (verified && *verified == *stamp) {
                    observed = metadata.rawRatingFields;
                    // A replacement can keep size and modification time, but not the
                    // change time. A review confirms what it has observed itself.
                    scannedBytes = !request.unattended
                        || (!tracks.null(10) && verified->ctimeSeconds < tracks.integer(10));
                    write(assignments.db, "INSERT OR REPLACE INTO media_witness VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)",
                        request.operation, path, std::to_string(verified->device),
                        std::to_string(verified->inode), verified->signature.size, verified->signature.mtimeSeconds,
                        verified->signature.mtimeNanoseconds, verified->ctimeSeconds, RowId(verified->ctimeNanoseconds));
                } else {
                    metadata = {};
                }
            }
        }
        const auto raw = observeFileRating(metadata);
        const auto addRaw = [&](std::string_view key, const std::optional<std::vector<std::string>> &values, Value &out) {
            if (!values) return;
            Value::Array items;
            for (const auto &value : *values) items.push_back(text(value));
            setMember(out, key, Value{std::move(items)});
        };
        if (raw.fields.rating || raw.fields.fmps) {
            auto observations = fields({{"scale", text(tracks.text(2))}, {"native_observed", yes(observed)}});
            addRaw("RATING", raw.fields.rating, observations);
            addRaw("FMPS_RATING", raw.fields.fmps, observations);
            if (observed && scannedBytes && raw.value) setMember(observations, "exact", number(*raw.value));
            evidence(held.file, "org.muzaiten.raw-rating/1", std::move(observations));
        }
        if (!scannedBytes) {
            note("file_changed_after_scan", path);
        } else if (observed && raw.value && tracks.text(2) == "musicbee-compatible") {
            if (!headCount && !hasMirror && scanned == std::min(100, ((*raw.value + 5) / 10) * 10)) {
                annotation(held.recording, "rating/1", "tag-observation:" + path, 0, number(*raw.value));
                setMember(disposition, "exact_from_tag", number(*raw.value));
            } else if (headCount && heads.integer(2) < headCount) {
                note("stale_tag_after_clear", path);
            } else if (headCount && (headCount > 1 || heads.integer(1) != *raw.value)) {
                note(hasMirror ? "tag_disagrees" : "write_completion_unknown", path);
            } else if (!headCount) {
                note("tag_scan_disagrees", path);
            }
        } else if (raw.fields.rating || raw.fields.fmps) {
            note("unknown_tag_scale", path);
        } else if (scanned || headCount || hasMirror) {
            note("raw_tag_unavailable", path);
        }
        evidence(held.recording, "org.muzaiten.rating-reconstruction/1", std::move(disposition));
    }
}

Value Converter::occurrence(std::string_view key, std::string_view original, Value display,
    std::string_view status, Value details)
{
    const auto path = localPath(original);
    const auto held = lookup(path);
    if (status == "resolved" && held.file.empty()) {
        status = "unresolved";
        note("unavailable_occurrence_source", path.empty() ? key : path);
    }
    auto row = fields({{"id", text(id("occurrence", key))}, {"display", std::move(display)},
        {"recording", status == "resolved" ? text(held.recording) : Value{}},
        {"status", text(status)}});
    if (status == "resolved") setMember(row, "bound_to", text(held.file));
    if (const auto *entries = get<Value::Map>(&details); entries && !entries->empty())
        setMember(row, "extensions", fields({{legacyKey, std::move(details)}}));
    return row;
}

void Converter::playlistRows()
{
    const bool scanMissing = nj::getInt(nj::getObjectOrEmpty(source.preview(), "stores"), "playlists") == 5;
    Query lists(playlists, "SELECT id,name,comment FROM playlists ORDER BY id");
    while (lists.next()) {
        const auto key = coordinate("playlist", lists.integer(0));
        auto section = fields({{"playlist", text(id("playlist", key))},
            {"revision", text(id("revision", key + ':' + request.sourceDigest))}, {"kind", text("playlist")},
            {"name", text(lists.text(1))}});
        if (!lists.null(2)) setMember(section, "description", text(lists.text(2)));
        emitRecord(Section, section);
        Query items(playlists, std::string(R"(SELECT id,ordinal,track_path,title_snapshot,artist_snapshot,album_snapshot,
            duration_ms,status,comment,)") + (scanMissing ? "scan_missing" : "NULL") +
            ',' + playlistMatchColumns + " FROM playlist_items WHERE playlist_id=?1 ORDER BY ordinal,id", lists.integer(0));
        std::optional<RowId> previous;
        while (items.next()) {
            step();
            if (previous && *previous == items.integer(1))
                fail(CoreErrorCode::Rejected, "Legacy playlist has duplicate ordinals");
            previous = items.integer(1);
            const auto status = items.text(7);
            const bool resolved = oneOf(status, "matched|approx|approximate");
            if (!resolved && !oneOf(status, "missing|pending|multi"))
                fail(CoreErrorCode::Rejected, "Unrecognized legacy playlist item state");
            auto display = object();
            for (const auto &[col, name] : {std::pair{3, "title"}, {4, "artist"}, {5, "album"}})
                if (!items.null(col)) setMember(display, name, text(items.text(col)));
            if (items.integer(6) > 0) setMember(display, "duration_ms", number(items.integer(6)));
            auto details = fields({{"row", number(items.integer(0))}, {"ordinal", number(items.integer(1))},
                {"status", text(status)}});
            if (!items.null(9)) setMember(details, "scan_missing", yes(items.integer(9) == 1));
            const auto row = occurrence(coordinate("playlist-item", items.integer(0)), items.text(2),
                std::move(display), status == "missing" ? "missing" :
                resolved ? "resolved" : "unresolved", std::move(details));
            emitRecord(Occurrence, row);
            const auto occId = textMember(row, "id");
            emitRecord(Evidence, playlistMatch(occId, origin, items, 10));
            if (!items.null(8) && !items.text(8).empty()) {
                const auto commentAt = !items.null(15) ? milliseconds(items.integer(15))
                    : !items.null(14) ? milliseconds(items.integer(14)) : RowId(0);
                annotation(occId, "comment/1", coordinate("playlist-item-comment", items.integer(0)),
                    commentAt, text(items.text(8)));
            }
        }
    }
}

void Converter::queue(const Json &body, const Json &cursor, std::string_view role, std::ptrdiff_t ordinal)
{
    const bool live = role == "current";
    const auto legacyId = muzaiten::native::getString(body, live ? "queueId" : "id");
    const auto name = muzaiten::native::getString(body, "name");
    const auto heldKey = role == "saved" ? name : legacyId;
    const auto key = "queue:" + std::string(role) + ':' +
        (heldKey.empty() ? "ordinal:" + std::to_string(ordinal) : "key:" + heldKey);
    once("queue", key);
    const auto playlistId = id("playlist", key);
    Json tracks = Json::array();
    for (const auto &entry : nj::getArrayOrEmpty(body, "tracks")) {
        if (nj::dumpJson(entry).size() > metadataBytes)
            fail(CoreErrorCode::ResourceRefused, "A queue place exceeds its record limit");
        if (nj::getString(entry, "path").empty()) note("empty_queue_place", key);
        else tracks.push_back(entry);
    }
    auto current = nj::getInt64(cursor, "index", -1);
    auto next = nj::getInt64(cursor, "playNextInsertIndex", current + 1);
    current = std::clamp<std::int64_t>(current, -1, static_cast<std::int64_t>(tracks.size()) - 1);
    next = current < 0 ? -1 : std::clamp<std::int64_t>(next, current + 1, static_cast<std::int64_t>(tracks.size()));
    auto sourceKind = muzaiten::native::getString(body, live ? "queueSourceKind" : "sourceKind");
    if (!oneOf(sourceKind, "queue|album|playlist")) sourceKind = "queue";
    const Json *sourceId = nj::findField(body, live ? "queueSourcePlaylistId" : "sourcePlaylistId");
    const std::int64_t playlist = (sourceId && sourceId->is_string())
        ? parseInt64OrZero(nj::getStringOr(*sourceId))
        : (sourceId ? nj::getInt64Or(*sourceId, 0) : 0);
    const std::int64_t savedAt = nj::getInt64(body, "savedAt", 0);
    auto metadata = fields({{"role", text(role)}, {"key", text(playlistId)},
        {"name", text(name)}, {"current_index", number(current)}, {"play_next_index", number(next)},
        {"source_kind", text(sourceKind)}, {"source_name", text(muzaiten::native::getString(body, live ? "queueSourceName" : "sourceName"))},
        {"saved_at", number(savedAt)},
        {"ring_sequence", number(savedAt > 0 ? savedAt : 0)},
        {"radio_session", text(role == "radio" ? legacyId : std::string{})}});
    if (playlist) {
        if (Query(playlists, "SELECT 1 FROM playlists WHERE id=?1", playlist).next())
            setMember(metadata, "source_playlist", text(id("playlist", coordinate("playlist", playlist))));
        else note("orphaned_queue_playlist", key);
    }
    auto section = fields({{"playlist", text(playlistId)},
        {"revision", text(id("revision", key + ':' + request.sourceDigest))}, {"kind", text("queue")},
        {"extensions", fields({{queueKey, std::move(metadata)}, {legacyKey, fields({{"queue_id", text(legacyId)}})}})}});
    if (!name.empty()) setMember(section, "name", text(name));
    emitRecord(Section, section);
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto &track = tracks[i];
        const auto path = muzaiten::native::getString(track, "path");
        auto display = object();
        for (const auto &[captured, field] : {std::pair{"title", "title"}, {"artistName", "artist"}, {"albumTitle", "album"}}) {
            if (const Json *v = nj::findField(track, captured); v && v->is_string())
                setMember(display, field, text(v->get_ref<const std::string &>()));
        }
        std::int64_t duration = 0;
        if (const Json *durVal = nj::findField(track, "durationMs")) {
            if (durVal->is_string()) duration = parseInt64OrZero(nj::getStringOr(*durVal));
            else duration = nj::getInt64Or(*durVal, 0);
        }
        if (duration > 0) setMember(display, "duration_ms", number(duration));
        const auto occ = occurrence(key + ':' + std::to_string(i) + ':' + localPath(path), path,
            std::move(display), nj::getBool(track, "missing") ? "missing" : "resolved",
            fields({{"ordinal", number(static_cast<RowId>(i))}}));
        emitRecord(Occurrence, occ);
        if (path.starts_with("muzaiten-ext:") || path.starts_with("ext:")) {
            evidence(textMember(occ, "id"), playlistItemMetadataKind,
                fields({{"media_uri", text(path)}}));
        }
    }
}

void Converter::queueRows()
{
    const auto read = [&](std::string_view key) -> std::optional<Json> {
        Query setting(state, "SELECT value FROM settings WHERE key=?1", key);
        return setting.next() ? std::optional(jsonObject(setting.text(0), queueBytes)) : std::nullopt;
    };
    const auto structure = read("queue.state");
    const auto cursor = read("queue.cursor");
    if (structure) {
        const auto structQid = nj::getString(*structure, "queueId");
        const auto *cursorQid = cursor ? nj::findField(*cursor, "queueId") : nullptr;
        const auto *structQidVal = nj::findField(*structure, "queueId");
        const bool currentCursor = cursor && !structQid.empty() && cursorQid && structQidVal && *cursorQid == *structQidVal;
        if (cursor && !currentCursor) note("stale_queue_cursor", "queue.cursor");
        queue(*structure, currentCursor ? *cursor : *structure, "current");
    } else if (cursor) note("orphaned_queue_cursor", "queue.cursor");
    if (const auto saved = read("queue.snapshots")) {
        for (auto it = saved->begin(); it != saved->end(); ++it) {
            const auto &category = it.key();
            if (!oneOf(category, "saved|backlog|radioBacklog|previous")) note("unknown_queue_category", category);
        }
        const auto named = nj::getArrayOrEmpty(*saved, "saved");
        for (std::size_t i = 0; i < named.size(); ++i) {
            const auto &body = named[i];
            if (body.is_object() && !body.empty()) queue(body, body, "saved", static_cast<std::ptrdiff_t>(i));
        }
        std::unordered_set<std::string> ordinary, radio;
        std::ptrdiff_t slot = 0;
        const auto append = [&](const Json &body, bool forceRadio) {
            if (!body.is_object() || body.empty()) return;
            const bool isRadio = forceRadio || muzaiten::native::trimUnicode(nj::getString(body, "source")) == "radio";
            auto &seen = isRadio ? radio : ordinary;
            const auto legacyId = nj::getString(body, "id");
            if (!legacyId.empty() && seen.contains(legacyId)) return;
            if (!legacyId.empty()) seen.insert(legacyId);
            queue(body, body, isRadio ? "radio" : "auto", slot++);
        };
        for (const auto &value : nj::getArrayOrEmpty(*saved, "radioBacklog")) append(value, true);
        append(nj::getObjectOrEmpty(*saved, "previous"), false);
        for (const auto &value : nj::getArrayOrEmpty(*saved, "backlog")) append(value, false);
    }
}

void Converter::historyRows()
{
    const auto stamp = [](RowId secs) {
        return fields({{"utc", number(milliseconds(secs))}, {"precision", text("second")}, {"anchor", text("start")}});
    };
    const auto sourceOf = [&](Value &body, std::string_view path) {
        const auto held = lookup(localPath(path));
        if (!held.recording.empty()) setMember(body, "recording", text(held.recording));
        if (!held.file.empty()) setMember(body, "source", fields({{"file", text(held.file)}}));
    };
    const auto show = [](const Query &rows, int first) {
        auto display = object();
        for (const auto &[offset, name] : {std::pair{0, "title"}, {1, "artist"}, {2, "album"}})
            if (!rows.null(first + offset)) setMember(display, name, text(rows.text(first + offset)));
        return display;
    };
    const auto stream = entity(History, "listens", fields({{"listener", text(listener)}, {"kind", text("bridge")}}));
    Query local(history, "SELECT id,listened_at,title,artist,album,path,duration_ms FROM listens ORDER BY id");
    while (local.next()) {
        step();
        auto display = show(local, 2);
        if (local.integer(6) > 0) setMember(display, "duration_ms", number(local.integer(6)));
        auto body = fields({{"history", text(stream)}, {"origin", text(origin)}, {"witness", text("bridge")},
            {"at", stamp(local.integer(1))}, {"display", std::move(display)}});
        sourceOf(body, local.text(5));
        if (!local.text(5).empty() && !member(body, "recording"))
            note("unmatched_history_source", coordinate("listen", local.integer(0)));
        const auto listen = entity(Listen, coordinate("listen", local.integer(0)), std::move(body));
        evidence(listen, "org.muzaiten.native-row/1", fields({{"table", text("listens")},
            {"rowid", number(local.integer(0))}, {"columns", fields({{"path", text(localPath(local.text(5)))}})}}),
            milliseconds(local.integer(1)));
    }

    const bool hasCoordinates = nj::getInt(nj::getObjectOrEmpty(source.preview(), "stores"), "history", 0) == 9;
    Query providers(history, hasCoordinates
        ? "SELECT DISTINCT source,provider_account FROM imported_listens ORDER BY source,provider_account"
        : "SELECT DISTINCT source,NULL FROM imported_listens ORDER BY source");
    while (providers.next()) {
        const auto provider = std::string(providers.text(0));
        const auto account = std::string(providers.text(1));
        const bool qualified = !providers.null(1);
        const auto lineage = qualified
            ? "provider:" + hex(valueDigest(array({text(provider), text(account)}))) : "imported:" + provider;
        const auto imported = entity(History, lineage,
            fields({{"listener", text(listener)}, {"kind", text(qualified ? "imported" : "bridge")}}));
        Query rows(history, std::string("SELECT id,listened_at,title,artist,album,matched_track_path,mb_recording_id") +
            (hasCoordinates ? ",provider_account,provider_row,provider_evidence,typeof(provider_evidence)" : ",NULL,NULL,NULL,NULL") +
            " FROM imported_listens WHERE source=?1" + (qualified ? " AND provider_account=?2" :
                hasCoordinates ? " AND provider_account IS NULL" : "") + " ORDER BY id", provider);
        if (qualified) rows.bindText(2, account);
        while (rows.next()) {
            step();
            if (qualified == rows.null(8) || (!qualified && !rows.null(9)))
                fail(CoreErrorCode::Rejected, "Imported History provider attribution is incomplete");
            auto body = fields({{"history", text(imported)}, {"origin", text(origin)},
                {"witness", text(qualified ? "provider-row" : "bridge")},
                {"at", stamp(rows.integer(1))}, {"display", show(rows, 2)}});
            sourceOf(body, rows.text(5));
            if (!rows.text(5).empty() && !member(body, "recording"))
                note("unmatched_history_source", coordinate("imported-listen", rows.integer(0)));
            const auto previous = coordinate("imported-listen", rows.integer(0));
            if (qualified && assignments.assigned("listen", previous))
                fail(CoreErrorCode::WrongOwner, "Previously unkeyed History row claims a new provider identity");
            const auto key = qualified
                ? "provider-listen:" + hex(valueDigest(array({text(provider), text(account), text(rows.text(8))})))
                : previous;
            const auto listen = entity(Listen, key, std::move(body));
            auto provenance = fields({{"provider", text(provider)}, {"source_row", number(rows.integer(0))},
                {"stated_recording_key", text(rows.text(6))}, {"identity", text(qualified ? "provider-row" : "local-row")}});
            for (const auto &[column, field] : {std::pair{7, "provider_account"}, {8, "provider_row"}}) {
                if (rows.null(column)) continue;
                const auto value = rows.text(column);
                if (value.empty() || value.size() > 1024 || !muzaiten::native::isValidUtf8(value) ||
                    value.find('\0') != std::string_view::npos)
                    fail(CoreErrorCode::Rejected, "Invalid imported History provider identity");
                setMember(provenance, field, text(value));
            }
            if (!rows.null(9)) {
                if (rows.text(10) != "blob")
                    fail(CoreErrorCode::Rejected, "Imported History provider evidence must be stored as a BLOB");
                setMember(provenance, "provider_evidence", providerEvidence(rows.bytes(9)));
            }
            evidence(listen, "org.muzaiten.legacy-import/1", std::move(provenance), milliseconds(rows.integer(1)));
        }
    }
}

void Converter::recoveredEvent(std::string_view kind, std::string_view key, RowId sequence, const Json &body)
{
    const auto event = id("evidence", key);
    const auto json = muzaiten::native::dumpJsonSafe(checkpointEventBodyJson(body));
    extension("org.muzaiten.recovery-event-" + hex(valueDigest(text(event))) + "/1",
        fields({{"sequence", number(sequence)}, {"id", text(event)}, {"kind", text(kind)},
            {"json", Value{Bytes(json.begin(), json.end())}}}));
}

void Converter::playEvents()
{
    RowId sequence = 0;
    Query plays(history, R"(SELECT id,started_at,ended_at,played_ms,duration_ms,
        CASE WHEN completion IS NOT NULL THEN printf('%!.26g',completion) END,outcome,
        user_initiated,source,shuffle_mode,track_path,previous_track_path,session_id,track_json FROM play_events ORDER BY id)");
    while (plays.next()) {
        step();
        auto track = jsonObject(plays.text(13));
        track["path"] = localPath(plays.text(10));
        track.erase("recording");
        track.erase("file");
        const auto held = lookup(localPath(plays.text(10)));
        if (!held.recording.empty()) track["recording"] = held.recording;
        if (!held.file.empty()) track["file"] = held.file;
        const auto prior = lookup(localPath(plays.text(11)));
        Json body{
            {"started_at", plays.integer(1)},
            {"played_ms", plays.integer(3)},
            {"outcome", std::string(plays.text(6))},
            {"user_initiated", plays.integer(7) != 0},
            {"source", std::string(plays.text(8))},
            {"shuffle_mode", std::string(plays.text(9))},
            {"previous", localPath(plays.text(11))},
            {"previous_recording", prior.recording},
            {"session_id", std::string(plays.text(12))},
            {"track", std::move(track)},
        };
        if (!plays.null(2)) body["ended_at"] = plays.integer(2);
        if (!plays.null(4)) body["duration_ms"] = plays.integer(4);
        if (!plays.null(5)) body["completion"] = parseDoubleOrZero(plays.text(5));
        recoveredEvent("play-event/1", coordinate("play-event", plays.integer(0)), ++sequence, body);
    }
    Query removals(history, "SELECT id,occurred_at,track_path,was_radio_pick,was_unheard,radio_active FROM queue_removals ORDER BY id");
    while (removals.next()) {
        const auto held = lookup(localPath(removals.text(2)));
        recoveredEvent("org.muzaiten.queue-removal/1", coordinate("queue-removal", removals.integer(0)), ++sequence,
            Json{
                {"occurred_at", removals.integer(1)},
                {"recording", held.recording},
                {"paths", Json::array({localPath(removals.text(2))})},
                {"was_radio_pick", removals.integer(3) != 0},
                {"was_unheard", removals.integer(4) != 0},
                {"radio_active", removals.integer(5) != 0},
            });
    }
    Query picks(history, R"(SELECT id,occurred_at,track_path,session_kind,exploration,weights_json,
        components_json,printf('%!.26g',score) FROM radio_picks ORDER BY id)");
    while (picks.next()) {
        const auto held = lookup(localPath(picks.text(2)));
        const auto parsedComp = muzaiten::native::parseJson(picks.text(6));
        const Json components = (parsedComp && parsedComp->is_array()) ? *parsedComp : Json::array();
        recoveredEvent("org.muzaiten.radio-pick/1", coordinate("radio-pick", picks.integer(0)), ++sequence,
            Json{
                {"occurred_at", picks.integer(1)},
                {"recording", held.recording},
                {"paths", Json::array({localPath(picks.text(2))})},
                {"session_kind", std::string(picks.text(3))},
                {"exploration", picks.integer(4)},
                {"weights", jsonObject(picks.text(5))},
                {"components", components},
                {"score", parseDoubleOrZero(picks.text(7))},
            });
    }
}

void Converter::deliveryRows()
{
    const bool routeTable = Query(library,
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='scrobbler_session_routes'").next();
    Query migration(history, "SELECT value FROM meta WHERE key='deliveriesMigratedFromLegacyFlags'");
    const bool migrated = migration.next();
    if (migrated && migration.text(0) != "1")
        fail(CoreErrorCode::Rejected, "Unrecognized legacy delivery migration marker");
    const auto sourceCut = id("generation", request.sourceDigest);
    assignments.db.exec(R"(CREATE TABLE IF NOT EXISTS delivery_preview(
        cut TEXT NOT NULL, listen_id TEXT NOT NULL, destination TEXT NOT NULL, marked_sent INTEGER NOT NULL,
        route TEXT NOT NULL, PRIMARY KEY(cut,listen_id,destination)) WITHOUT ROWID)");
    write(assignments.db, "DELETE FROM delivery_preview WHERE cut=?1", sourceCut);
    const auto remember = [&](RowId row, std::string_view target, bool sent) {
        checkCancelled(stop);
        const auto listenerId = id("listen", coordinate("listen", row));
        std::string mode = sent ? "legacy-marked" : "needs-local-credential";
        if (!sent) {
            const auto key = target == "lastfm" ? "lastfm.sessionKey" : target == "listenbrainz" ? "listenbrainz.token"
                : "scrobble.destination." + std::string(target) + ".token";
            if (Query(library, "SELECT 1 FROM app_settings WHERE key=?1 AND value<>''", key).next())
                mode = "legacy-route";
            if (routeTable) {
                Query route(library, "SELECT backend FROM scrobbler_session_routes WHERE id=?1", target);
                if (route.next()) {
                    const auto backend = route.text(0);
                    if (backend == "keyring" || backend == "passphrase") mode = "protected-slot";
                    else if (backend == "session-memory") mode = "session-only-restart";
                    else if (backend == "disconnected") mode = "disconnected";
                    else mode = "unknown-private-route";
                }
            }
        }
        write(assignments.db, "INSERT INTO delivery_preview VALUES(?1,?2,?3,?4,?5)", sourceCut,
            listenerId, target, RowId(sent), mode);
    };
    Query delivery(history, "SELECT listen_id,destination_id,sent FROM listen_deliveries ORDER BY listen_id,destination_id");
    while (delivery.next()) remember(delivery.integer(0), delivery.text(1), delivery.integer(2) != 0);
    if (!migrated) {
        for (const auto &[target, flags] : {std::pair{"lastfm", "l.owed_lastfm,l.sent_lastfm"},
                {"listenbrainz", "l.owed_listenbrainz,l.sent_listenbrainz"}}) {
            Query fallback(history, std::string("SELECT l.id,") + flags + " FROM listens l WHERE NOT EXISTS("
                "SELECT 1 FROM listen_deliveries d WHERE d.listen_id=l.id AND d.destination_id=?1)", target);
            while (fallback.next())
                if (fallback.integer(1)) remember(fallback.integer(0), target, fallback.integer(2) != 0);
        }
    }
    Query countsByRoute(assignments.db, R"(SELECT destination,route,marked_sent,count(*) FROM delivery_preview
        WHERE cut=?1 GROUP BY destination,route,marked_sent ORDER BY destination,route LIMIT 65)", sourceCut);
    while (countsByRoute.next()) {
        if (routes.size() == 64) {
            note("additional_destination_groups", "private lineage delivery_preview");
            break;
        }
        routes.push_back(Json{
            {"destination", std::string(countsByRoute.text(0))},
            {"route", std::string(countsByRoute.text(1))},
            {"sent", countsByRoute.integer(2) != 0},
            {"count", countsByRoute.integer(3)},
            {"execution", "deferred"},
        });
    }
}

std::unique_ptr<Database> readPlaybackWitnesses(const std::filesystem::path &path)
{
    StorePaths::checkDatabase(path.string(), path.parent_path(), true);
    const auto info = StorePaths::privateFile(path);
    if (!info) return {};
    if (info->st_mode & 077) fail(CoreErrorCode::UnsafePath, "Playback witness database must be private");
    for (const auto *suffix : {"-journal", "-wal", "-shm"}) {
        const auto sidecar = StorePaths::privateFile(path.native() + suffix);
        if (sidecar && (sidecar->st_mode & 077))
            fail(CoreErrorCode::UnsafePath, "Playback witness database must be private");
    }
    auto db = std::make_unique<Database>(path, false, true);
    if (pragma(*db, "PRAGMA application_id") != playbackWitnessAppId)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    return db;
}

bool hasTable(const Database &db, std::string_view name)
{
    return Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1", name).next();
}

struct WitnessColumnSpec {
    std::string_view name;
    std::string_view type;
    RowId pk;
};

constexpr std::array<WitnessColumnSpec, 11> automaticWitnessColumns{{
    {"file", "TEXT", 1},
    {"recording", "TEXT", 2},
    {"path", "TEXT", 0},
    {"device", "TEXT", 0},
    {"inode", "TEXT", 0},
    {"bytes", "INTEGER", 0},
    {"mtime", "INTEGER", 0},
    {"mtime_ns", "INTEGER", 0},
    {"ctime", "INTEGER", 0},
    {"ctime_ns", "INTEGER", 0},
    {"duration", "INTEGER", 0},
}};

constexpr std::array<WitnessColumnSpec, 13> reviewedWitnessColumns{{
    {"file", "TEXT", 1},
    {"recording", "TEXT", 2},
    {"path", "TEXT", 0},
    {"device", "TEXT", 0},
    {"inode", "TEXT", 0},
    {"bytes", "INTEGER", 0},
    {"mtime", "INTEGER", 0},
    {"mtime_ns", "INTEGER", 0},
    {"ctime", "INTEGER", 0},
    {"ctime_ns", "INTEGER", 0},
    {"duration", "INTEGER", 0},
    {"reviewed_at", "INTEGER", 0},
    {"review_digest", "TEXT", 0},
}};

constexpr std::string_view automaticWitnessTableBody =
    "witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
    "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
    "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
    "PRIMARY KEY(file,recording)) WITHOUT ROWID";

constexpr std::string_view reviewedWitnessTableBody =
    "reviewed_witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
    "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
    "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
    "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,PRIMARY KEY(file,recording)) WITHOUT ROWID";

bool equalAsciiIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto lower = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c; };
        if (lower(ca) != lower(cb)) return false;
    }
    return true;
}

std::optional<std::string> normalizeWitnessSql(std::string_view sql)
{
    std::string out;
    out.reserve(sql.size());
    bool pendingSpace = false;
    for (const char ch : sql) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte == 0) return std::nullopt;
        if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f' || byte == '\v') {
            if (!out.empty() && out.back() != '(' && out.back() != ',') pendingSpace = true;
            continue;
        }
        if (byte == '(' || byte == ',' || byte == ')') {
            pendingSpace = false;
        } else if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(ch);
    }
    return out;
}

void verifyPrepareWitnessStatement(const Database &db, std::string_view sql)
{
    sqlite3_stmt *raw = nullptr;
    const int status = sqlite3_prepare_v2(db.get(), sql.data(), static_cast<int>(sql.size()), &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    if (status == SQLITE_OK) return;
    if ((status & 0xff) == SQLITE_ERROR)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    db.check(status);
}

void validateWitnessTableSchema(const Database &db, std::string_view table,
    std::span<const WitnessColumnSpec> expected, std::string_view expectedTableBody)
{
    Query ddl(db, "SELECT sql FROM sqlite_master WHERE type='table' AND name=?1", table);
    if (!ddl.next() || ddl.null(0))
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    const auto normalized = normalizeWitnessSql(ddl.text(0));
    const auto expectedDdl = std::string("CREATE TABLE ") + std::string(expectedTableBody);
    if (!normalized || !equalAsciiIgnoreCase(*normalized, expectedDdl))
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    // A WITHOUT ROWID table has no implicit _rowid_ column.
    {
        const auto rowidProbe = "SELECT _rowid_ FROM " + std::string(table) + " LIMIT 0";
        sqlite3_stmt *raw = nullptr;
        const int status = sqlite3_prepare_v2(db.get(), rowidProbe.c_str(), static_cast<int>(rowidProbe.size()), &raw, nullptr);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
        if (status == SQLITE_OK)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        if ((status & 0xff) != SQLITE_ERROR) db.check(status);
    }

    Query columns(db, "PRAGMA table_xinfo(" + std::string(table) + ")");
    std::size_t index = 0;
    while (columns.next()) {
        if (index >= expected.size())
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        const auto &spec = expected[index];
        if (columns.integer(0) != static_cast<RowId>(index) ||
            columns.text(1) != spec.name ||
            !equalAsciiIgnoreCase(columns.text(2), spec.type) ||
            columns.integer(3) != 1 ||
            !columns.null(4) ||
            columns.integer(5) != spec.pk ||
            columns.integer(6) != 0)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        ++index;
    }
    if (index != expected.size())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    if (Query(db, "PRAGMA foreign_key_list(" + std::string(table) + ")").next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    Query indexes(db, "PRAGMA index_list(" + std::string(table) + ")");
    if (!indexes.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    const auto indexName = std::string(indexes.text(1));
    const bool validPrimaryIndex = indexes.integer(2) == 1 && indexes.text(3) == "pk" && indexes.integer(4) == 0 &&
        !indexName.empty() &&
        indexName.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_") == std::string::npos;
    if (!validPrimaryIndex || indexes.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    Query keyInfo(db, "PRAGMA index_xinfo(\"" + indexName + "\")");
    int keyColumns = 0;
    while (keyInfo.next()) {
        if (keyInfo.integer(5) == 0) continue;
        if ((keyColumns == 0 && (keyInfo.integer(0) != 0 || keyInfo.integer(1) != 0 ||
                keyInfo.text(2) != "file" || keyInfo.integer(3) != 0 || keyInfo.text(4) != "BINARY")) ||
            (keyColumns == 1 && (keyInfo.integer(0) != 1 || keyInfo.integer(1) != 1 ||
                keyInfo.text(2) != "recording" || keyInfo.integer(3) != 0 || keyInfo.text(4) != "BINARY")) ||
            keyColumns >= 2)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        ++keyColumns;
    }
    if (keyColumns != 2)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
}

void validatePlaybackWitnessSchema(const Database &db)
{
    Query unexpected(db, R"(SELECT 1 FROM sqlite_master
        WHERE NOT (type='table' AND (name IN ('witness','reviewed_witness') OR name GLOB 'sqlite_stat[1-4]')))");
    if (unexpected.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    const bool hasAutomatic = hasTable(db, "witness");
    const bool hasReviewed = hasTable(db, "reviewed_witness");
    if (!hasAutomatic && !hasReviewed)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    if (hasAutomatic) {
        validateWitnessTableSchema(db, "witness", automaticWitnessColumns, automaticWitnessTableBody);
        verifyPrepareWitnessStatement(db,
            "EXPLAIN INSERT INTO witness VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)"
            " ON CONFLICT(file,recording) DO NOTHING");
        Query rows(db, "SELECT path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration "
                       "FROM witness WHERE file='' AND recording='' LIMIT 1");
        (void)rows.next();
    }
    if (hasReviewed) {
        validateWitnessTableSchema(db, "reviewed_witness", reviewedWitnessColumns, reviewedWitnessTableBody);
        verifyPrepareWitnessStatement(db,
            "EXPLAIN INSERT INTO reviewed_witness VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)"
            " ON CONFLICT(file,recording) DO UPDATE SET path=excluded.path,device=excluded.device,inode=excluded.inode,"
            "bytes=excluded.bytes,mtime=excluded.mtime,mtime_ns=excluded.mtime_ns,ctime=excluded.ctime,"
            "ctime_ns=excluded.ctime_ns,duration=excluded.duration,reviewed_at=excluded.reviewed_at,"
            "review_digest=excluded.review_digest");
        Query rows(db, "SELECT path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration,"
                       "reviewed_at,review_digest FROM reviewed_witness WHERE file='' AND recording='' LIMIT 1");
        (void)rows.next();
    }
}

void validatePlaybackWitnesses(const Database &db)
{
    validatePlaybackWitnessSchema(db);
    Query integrity(db, "PRAGMA quick_check");
    if (!integrity.next() || integrity.text(0) != "ok" || integrity.next())
        fail(CoreErrorCode::Storage, "Existing playback witness database failed integrity check");
}

} // namespace

muzaiten::domain::LegacyPreparedRecords convert(const Capture &source,
    const muzaiten::domain::LegacyPreparation &request, const CaptureOptions &options)
{
    checkCancelled(options.stopped);
    return Converter(source, request, options).run();
}

std::string subjectCoordinate(std::string_view original)
{
    auto path = localPath(original);
    return path.empty() ? unavailable(original) : path;
}

void visitPlaylistMatches(const Capture &source, const LegacyPreparation &request, const CaptureOptions &options,
    std::string_view origin, std::string_view sourceGeneration, const LegacyMatchVisitor &visit)
{
    if (source.originIdentity() != request.sourceIdentity ||
        muzaiten::native::getString(source.preview(), "source_digest") != request.sourceDigest)
        fail(CoreErrorCode::StaleRevision, "Playlist matches require the exact adopted legacy cut");
    const auto registry = readLineage(request);
    const Transaction snapshot(registry, false);
    if (pragma(registry, "PRAGMA application_id") != 1297763394 ||
        !Query(registry, "SELECT 1 FROM legacy_source WHERE identity=?1", request.sourceIdentity).next() ||
        !Query(registry, "SELECT 1 FROM preparation WHERE operation=?1 AND digest=?2 AND media_root=?3",
            request.operation, request.sourceDigest, request.mediaRoot).next() ||
        requiredAssignment(registry, "origin", "legacy") != origin ||
        requiredAssignment(registry, "generation", request.sourceDigest) != sourceGeneration)
        fail(CoreErrorCode::WrongOwner, "Playlist matches belong to another legacy preparation");

    const Database playlists(StorePaths::absolute(source.path(Store::Playlists)), false);
    verifyClosure(playlists, options.stopped);
    Query rows(playlists, std::string("SELECT playlist_id,id,ordinal,") + playlistMatchColumns +
        " FROM playlist_items ORDER BY playlist_id,ordinal,id");
    std::optional<RowId> inputPlaylist;
    std::string playlist;
    while (rows.next()) {
        checkCancelled(options.stopped);
        if (inputPlaylist != rows.integer(0)) {
            inputPlaylist = rows.integer(0);
            playlist = requiredAssignment(registry, "playlist", coordinate("playlist", *inputPlaylist));
        }
        const auto occurrence = requiredAssignment(registry, "occurrence", coordinate("playlist-item", rows.integer(1)));
        visit(playlist, rows.integer(1), rows.integer(2), playlistMatch(occurrence, origin, rows, 3));
    }
}

void verifyMedia(const LegacyPreparation &request, const std::string &digest, const CaptureOptions &options)
{
    const auto registry = readLineage(request);
    if (pragma(registry, "PRAGMA application_id") != 1297763394 ||
        !Query(registry, "SELECT 1 FROM legacy_source WHERE identity=?1", request.sourceIdentity).next() ||
        mediaDigest(registry, request, options.stopped, true) != digest)
        fail(CoreErrorCode::StaleRevision, "The recorded media observations differ from the reviewed cut");
}

void copyLibraryScope(const Capture &source, const std::string &runtimeLibrary, bool ordinaryInstallation,
    const CaptureOptions &options)
{
    const Database legacy(StorePaths::absolute(source.path(Store::Library)), false);
    const Database runtime(StorePaths::absolute(runtimeLibrary), true);
    Transaction transaction(runtime);
    runtime.exec("DELETE FROM scan_roots");
    Query roots(legacy, R"(SELECT path,name,library_enabled,created_at,updated_at,scan_enabled FROM scan_roots ORDER BY id)");
    while (roots.next()) {
        checkCancelled(options.stopped);
        const auto path = localPath(roots.text(0));
        if (path.empty()) fail(CoreErrorCode::Rejected, "Legacy scan root has no local directory");
        const auto name = roots.null(1) ? std::nullopt : std::optional(roots.text(1));
        const auto updated = roots.null(4) ? std::nullopt : std::optional(roots.text(4));
        write(runtime, "INSERT INTO scan_roots(path,name,scan_enabled,library_enabled,created_at,updated_at)"
            " VALUES(?1,?2,?6,?3,?4,?5)", path, name, roots.integer(2), roots.text(3), updated,
            ordinaryInstallation ? roots.integer(5) : 0);
    }
    transaction.commit();
}

bool carriesLibrarySetting(std::string_view key)
{
    const auto name = nj::toLowerAscii(key);
    for (const auto *owned : {"scrobble.destinations", "scrobble.offline", "scrobble.threshold", "lastfm.enabled",
             "listenbrainz.enabled", "queue.state", "queue.snapshots"})
        if (name == owned) return false;
    for (const auto *old : {"startup.", "core."})
        if (name.starts_with(old)) return false;
    // Words end at a separator and before a capital. Matching their ends finds
    // accessToken, api-key and sessionKeys, and leaves search.tokenizer alone.
    std::string words;
    const auto capital = [&](std::size_t at) { return key[at] >= 'A' && key[at] <= 'Z'; };
    for (std::size_t i = 0; i < key.size(); ++i) {
        const bool letter = (name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9');
        if (!letter || (i && capital(i) && !capital(i - 1))) words += ' ';
        if (letter) words += name[i];
    }
    words += ' ';
    for (const std::string secret : {"token", "secret", "password", "passphrase", "pass phrase", "credential", "cookie",
             "apikey", "api key", "sessionkey", "session key", "privatekey", "private key", "accesskey", "access key"})
        if (words.contains(secret + ' ') || words.contains(secret + "s ")) return false;
    return true;
}

void copyLibrarySettings(const Capture &source, const std::string &runtimeLibrary, const CaptureOptions &options)
{
    const Database original(StorePaths::absolute(source.path(Store::Library)), false);
    const Database runtime(StorePaths::absolute(runtimeLibrary), true);
    Transaction transaction(runtime);
    Query settings(original, "SELECT key,value,updated_at FROM app_settings");
    while (settings.next()) {
        checkCancelled(options.stopped);
        if (!carriesLibrarySetting(settings.text(0))) continue;
        write(runtime, "INSERT INTO app_settings(key,value,updated_at) VALUES(?1,?2,?3)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at",
            settings.text(0), settings.text(1), settings.text(2));
    }
    Query profiles(original, "SELECT name,weights_json,updated_at FROM radio_weight_profiles");
    while (profiles.next())
        write(runtime, "INSERT INTO radio_weight_profiles(name,weights_json,updated_at) VALUES(?1,?2,?3)"
            " ON CONFLICT(name) DO UPDATE SET weights_json=excluded.weights_json, updated_at=excluded.updated_at",
            profiles.text(0), profiles.text(1), profiles.text(2));
    transaction.commit();
}

void copyInstallationSettings(const Capture &source, const std::string &runtimeState, const CaptureOptions &options)
{
    const Database original(StorePaths::absolute(source.path(Store::State)), false);
    const Database destination(StorePaths::absolute(runtimeState), true);
    Transaction transaction(destination);
    Query settings(original, "SELECT key,value,updated_at FROM settings WHERE key NOT IN ('queue.state','queue.snapshots')");
    while (settings.next()) {
        checkCancelled(options.stopped);
        write(destination, "INSERT INTO settings(key,value,updated_at) VALUES(?1,?2,?3)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value, updated_at=excluded.updated_at",
            settings.text(0), settings.text(1), settings.text(2));
    }
    transaction.commit();
}

void retainPlaybackWitnesses(const Capture &source, const LegacyPreparation &request,
    const AppPaths::Profile &runtime, const CaptureOptions &options)
{
    const auto state = StorePaths::absolute(runtime.state);
    const auto target = state / playbackWitnessName;
    StorePaths::checkDatabase(target.string(), state, true);

    const int parent = ::open(state.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) fail(CoreErrorCode::Storage, "Cannot open legacy playback witness directory");
    struct DirectoryGuard {
        int fd;
        ~DirectoryGuard() { if (fd >= 0) ::close(fd); }
    } parentGuard{parent};
    struct stat stateInfo{};
    if (::fstat(parent, &stateInfo) != 0 || !S_ISDIR(stateInfo.st_mode) ||
        stateInfo.st_uid != ::geteuid() || (stateInfo.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Legacy playback witness directory must be private");

    // A settled pair reads the kept sign-ins without the old library, so every
    // cut that becomes active replaces them. When it cannot, an earlier copy
    // must not stand in for them, and the adoption stays unsettled.
    const auto kept = state / legacyScrobbleSettingsName;
    if (!source.keepScrobbleSettings(runtime.cache, kept.string())) {
        for (const auto &path : {std::filesystem::path(request.home.data) / "generations" / legacySettledName, kept})
            if (::unlink(path.c_str()) != 0 && errno != ENOENT)
                fail(CoreErrorCode::Storage, "Cannot retire the kept scrobbler sign-ins");
    }

    if (const auto existing = readPlaybackWitnesses(target)) {
        validatePlaybackWitnesses(*existing);
        if (::fsync(parent) != 0) fail(CoreErrorCode::Storage, "Cannot sync legacy playback witnesses");
        return;
    }
    for (const auto *suffix : {"-journal", "-wal", "-shm"}) {
        if (StorePaths::privateFile(target.native() + suffix))
            fail(CoreErrorCode::UnsafePath, "Unexpected sidecar beside legacy playback witness database");
    }
    if (muzaiten::native::getString(source.preview(), "source_digest") != request.sourceDigest)
        fail(CoreErrorCode::StaleRevision, "Playback witnesses require the exact adopted legacy cut");

    const auto registryPath = request.workspace / ".legacy-lineage.sqlite";
    StorePaths::checkDatabase(registryPath.string(), request.workspace, true);
    const Database registry(registryPath, false);
    if (pragma(registry, "PRAGMA application_id") != 1297763394 ||
        !Query(registry, "SELECT 1 FROM legacy_source WHERE identity=?1", request.sourceIdentity).next() ||
        !Query(registry, "SELECT 1 FROM preparation WHERE operation=?1 AND digest=?2",
            request.operation, request.sourceDigest).next())
        fail(CoreErrorCode::WrongOwner, "Playback assignments do not belong to the adopted legacy cut");

    const auto staged = state / playbackWitnessStageName;
    StorePaths::checkDatabase(staged.string(), state, true);

    const std::string stageBase(playbackWitnessStageName);
    const std::array<std::string, 4> stageFiles{
        stageBase,
        stageBase + "-journal",
        stageBase + "-wal",
        stageBase + "-shm",
    };
    std::vector<std::pair<std::string, struct stat>> presentStageFiles;
    presentStageFiles.reserve(stageFiles.size());
    for (const auto &name : stageFiles) {
        struct stat info{};
        if (::fstatat(parent, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            fail(CoreErrorCode::UnsafePath, "Cannot inspect staged legacy playback witnesses");
        }
        if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1
            || (info.st_mode & 07777) != 0600)
            fail(CoreErrorCode::UnsafePath, "Staged legacy playback witnesses must be private owner read-write (0600)");
        presentStageFiles.emplace_back(name, info);
    }
    for (const auto &[name, expected] : presentStageFiles) {
        struct stat current{};
        if (::fstatat(parent, name.c_str(), &current, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            fail(CoreErrorCode::UnsafePath, "Cannot inspect staged legacy playback witnesses");
        }
        if (current.st_dev != expected.st_dev || current.st_ino != expected.st_ino
            || !S_ISREG(current.st_mode) || current.st_uid != ::geteuid()
            || current.st_nlink != 1 || (current.st_mode & 07777) != 0600)
            fail(CoreErrorCode::UnsafePath, "Staged legacy playback witnesses changed during cleanup");
        if (::unlinkat(parent, name.c_str(), 0) != 0 && errno != ENOENT)
            fail(CoreErrorCode::Storage, "Cannot remove interrupted legacy playback witnesses");
    }
    const std::string stageJournal = stageBase + "-journal";

    const auto original = StorePaths::absolute(source.path(Store::Library));
    const Database library(original, false);
    const auto corePath = state.parent_path().parent_path() / "core.sqlite";
    // The seal around a new or resumed selection locks the pair and keeps it still.
    const bool sealed = [&] {
        sqlite3 *raw = nullptr;
        const int opened = sqlite3_open_v2(corePath.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> probe(raw, sqlite3_close_v2);
        return opened == SQLITE_OK
            && sqlite3_exec(raw, "SELECT 1 FROM sqlite_master LIMIT 1", nullptr, nullptr, nullptr) == SQLITE_BUSY;
    }();
    const Database core(corePath, sealed ? DatabaseAccess::Immutable : DatabaseAccess::ReadOnly);
    struct StageGuard {
        int dir;
        const char *stage;
        const char *journal;
        int fd = -1;
        bool hasIdentity = false;
        dev_t dev = 0;
        ino_t ino = 0;
        bool published = false;
        ~StageGuard()
        {
            if (fd >= 0) ::close(fd);
            if (published) return;
            ::unlinkat(dir, journal, 0);
            if (hasIdentity) {
                struct stat current{};
                if (::fstatat(dir, stage, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
                    current.st_dev == dev && current.st_ino == ino)
                    ::unlinkat(dir, stage, 0);
            } else {
                ::unlinkat(dir, stage, 0);
            }
        }
    } stageGuard{parent, playbackWitnessStageName, stageJournal.c_str()};

    stageGuard.fd = ::openat(parent, playbackWitnessStageName,
        O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    struct stat stageInfo{};
    if (stageGuard.fd < 0 || ::fchmod(stageGuard.fd, 0600) != 0 || ::fstat(stageGuard.fd, &stageInfo) != 0 ||
        !S_ISREG(stageInfo.st_mode) || stageInfo.st_uid != ::geteuid() || stageInfo.st_nlink != 1 ||
        (stageInfo.st_mode & 077)) {
        if (stageGuard.fd < 0) stageGuard.published = true;
        fail(CoreErrorCode::Storage, "Cannot stage legacy playback witnesses");
    }
    stageGuard.hasIdentity = true;
    stageGuard.dev = stageInfo.st_dev;
    stageGuard.ino = stageInfo.st_ino;
    {
        const Database output(staged, true);
        output.exec(("PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; PRAGMA application_id=1297763408; "
                     "CREATE TABLE " + std::string(automaticWitnessTableBody)).c_str());
        Transaction transaction(output);
        std::unordered_set<std::string> enabledRoots;
        Query roots(library, "SELECT path FROM scan_roots WHERE library_enabled=1");
        while (roots.next()) enabledRoots.insert(std::string(roots.text(0).data(), roots.text(0).size()));
        Query rows(library, R"(SELECT path,file_size,file_mtime,CAST(strftime('%s',scanned_at) AS INTEGER),duration_ms FROM tracks
            WHERE metadata_scanned=1 AND missing=0 AND COALESCE(scan_error,'')='' AND file_size>0)");
        Query ids(registry, R"(SELECT f.id,r.id FROM assigned f JOIN assigned r ON r.coordinate=f.coordinate
            WHERE f.kind='file' AND f.coordinate=?1 AND r.kind='recording')");
        Query placed(core, R"(SELECT 1 FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid
            WHERE i.public_id=?1)");
        while (rows.next()) {
            checkCancelled(options.stopped);
            const auto path = localPath(rows.text(0));
            if (path.empty() || rows.null(3) || rows.integer(3) <= rows.integer(2)) continue;
            bool inLibrary = false;
            for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
                if (enabledRoots.contains(path.substr(0, slash ? slash : 1))) {
                    inLibrary = true;
                    break;
                }
            }
            if (!inLibrary) continue;
            ids.reset();
            ids.bindText(1, path);
            if (!ids.next()) continue;
            // Core compares a file it places with its record on use. Only a
            // file that a scan placed under another identity needs a witness.
            placed.reset();
            placed.bindText(1, ids.text(0));
            if (placed.next()) continue;
            const auto witness = directMediaWitness(path);
            // Native change time must precede the original scan's second. A replacement can preserve mtime.
            if (!witness || witness->signature.size != rows.integer(1) ||
                witness->signature.mtimeSeconds != rows.integer(2) || witness->ctimeSeconds >= rows.integer(3)) continue;
            write(output, "INSERT INTO witness VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)",
                ids.text(0), ids.text(1), path, std::to_string(witness->device), std::to_string(witness->inode),
                witness->signature.size, witness->signature.mtimeSeconds, witness->signature.mtimeNanoseconds,
                witness->ctimeSeconds, RowId(witness->ctimeNanoseconds), rows.integer(4));
        }
        transaction.commit();
    }
    checkCancelled(options.stopped);
    struct stat afterFd{}, afterPath{};
    if (::fstat(stageGuard.fd, &afterFd) != 0 ||
        ::fstatat(parent, playbackWitnessStageName, &afterPath, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(afterFd.st_mode) || afterFd.st_uid != ::geteuid() || afterFd.st_nlink != 1 ||
        (afterFd.st_mode & 077) || afterFd.st_size <= 0 ||
        afterFd.st_dev != stageInfo.st_dev || afterFd.st_ino != stageInfo.st_ino ||
        afterPath.st_dev != stageInfo.st_dev || afterPath.st_ino != stageInfo.st_ino ||
        !S_ISREG(afterPath.st_mode) || afterPath.st_uid != ::geteuid() || afterPath.st_nlink != 1 ||
        (afterPath.st_mode & 077))
        fail(CoreErrorCode::UnsafePath, "Staged legacy playback witnesses changed before publication");
    if (::fsync(stageGuard.fd) != 0)
        fail(CoreErrorCode::Storage, "Cannot sync staged legacy playback witnesses");
    if (::close(std::exchange(stageGuard.fd, -1)) != 0)
        fail(CoreErrorCode::Storage, "Cannot finish staged legacy playback witnesses");
    if (::renameat2(parent, playbackWitnessStageName, parent, playbackWitnessName, RENAME_NOREPLACE) != 0)
        fail(CoreErrorCode::Storage, "Cannot publish legacy playback witnesses");
    stageGuard.published = true;
    if (::fsync(parent) != 0) fail(CoreErrorCode::Storage, "Cannot sync legacy playback witnesses");
}

namespace {

void requireRead(CoreResult<void> result)
{
    if (!result) throw Failure{std::move(result.error())};
}

bool pathEnabled(std::string_view path, const std::optional<std::vector<std::string>> &roots)
{
    return roots && std::ranges::any_of(*roots, [&](const auto &root) {
        return path.starts_with(root == "/" ? root : root + '/');
    });
}

bool durationsAgree(RowId first, RowId second)
{
    return first > 0 && second > 0 && std::max(first, second) - std::min(first, second) <= 50;
}

bool acceptedFileBinding(const CoreStore &core, std::string_view file, std::string_view recording)
{
    const auto binding = checkedResult(core.linkHeads({std::string(file), "file-of", EntityTarget{std::string(recording)}}));
    return binding.state == LinkState::Accepted && !binding.negative;
}

std::string fileLocator(const CoreStore &core, std::string_view file)
{
    const auto held = checkedResult(core.find(file));
    return held && held->kind == "file" ? std::string(textMember(decodeRecord(held->body), "locator")) : std::string();
}

} // namespace

PlaybackWitnesses::PlaybackWitnesses(const CorePath &path) : m_path(path) {}
PlaybackWitnesses::~PlaybackWitnesses() = default;

void PlaybackWitnesses::ensureOpened()
{
    if (m_opened) return;
    m_opened = true;
    const auto &profile = m_path.profilePaths();
    const auto anchor = StoreGeneration::legacyAdoptionAnchor(profile, m_path.generationId().text());
    if (anchor.empty()) return;
    const auto state = StorePaths::absolute(
        (std::filesystem::path(profile.data) / "generations" / anchor / "bridge-runtime" / "state").string());
    m_witnesses = readPlaybackWitnesses(state / playbackWitnessName);
    if (m_witnesses) {
        validatePlaybackWitnessSchema(*m_witnesses);
        m_hasAutomatic = hasTable(*m_witnesses, "witness");
        m_hasReviewed = hasTable(*m_witnesses, "reviewed_witness");
        if (m_hasAutomatic) {
            m_automaticQuery = std::make_unique<Query>(*m_witnesses,
                "SELECT path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration "
                "FROM witness WHERE file=?1 AND recording=?2");
        }
        if (m_hasReviewed) {
            m_reviewedQuery = std::make_unique<Query>(*m_witnesses,
                "SELECT path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration "
                "FROM reviewed_witness WHERE file=?1 AND recording=?2");
        }
    }
}

bool PlaybackWitnesses::hasWitnesses()
{
    return storeResult([&] {
        ensureOpened();
        return m_witnesses != nullptr && (m_hasAutomatic || m_hasReviewed);
    }).value_or(false);
}

bool PlaybackWitnesses::visitOriginal(const CoreStore &core, std::string_view recording, std::string_view file,
    const std::optional<std::vector<std::string>> &roots, const std::function<void(const LocalDirectoryFile &)> &visit,
    FileCheck check)
{
    if (!roots || roots->empty() || !file.starts_with("file_") || !recording.starts_with("recording_")) return false;
    const auto result = storeResult([&] {
        ensureOpened();
        if (!m_witnesses) return false;
        const auto verify = [&](Query *stmt) {
            if (!stmt) return false;
            stmt->bindText(1, file);
            stmt->bindText(2, recording);
            const auto reset = muzaiten::native::makeScopeGuard([stmt] { stmt->reset(); });
            if (!stmt->next()) return false;
            const auto path = std::string(stmt->text(0));
            if (!pathEnabled(path, roots)) return false;
            const auto witness = storedFileWitness(*stmt, 1,
                {stmt->integer(5), stmt->integer(6), static_cast<int>(stmt->integer(7))});
            if (!witness) return false;
            const auto live = check == FileCheck::Recorded ? witness : directMediaWitness(path);
            if (!scanWitnessMatchesPersisted(*witness, live)) return false;
            const auto duration = stmt->integer(8);
            bool found = false;
            requireRead(core.visitCapturedLocalFile(path, *witness, [&](const LocalDirectoryFile &capture) {
                if (duration > 0 && !durationsAgree(duration, capture.durationMs)) return;
                if (!acceptedFileBinding(core, file, recording) ||
                    fileLocator(core, file) != locator(path)) return;
                found = true;
                visit(capture);
            }, *live));
            return found;
        };
        return (m_hasAutomatic && verify(m_automaticQuery.get()))
            || (m_hasReviewed && verify(m_reviewedQuery.get()));
    });
    return result.value_or(false);
}

namespace {

struct RelinkReferences {
    RowId playlists = 0, queues = 0;
    bool legacyOccurrence = false;
    Value display;
};

struct RelinkCandidate {
    std::string file, recording, path;
    ScanReadWitness witness;
    RowId duration;
};

struct RelinkPreview {
    Json report = Json::object();
    std::vector<RelinkCandidate> candidates;
    std::string digest;
};

std::shared_ptr<const CorePath> relinkCore(const StoreGeneration &generation)
{
    const auto selected = generation.selectedCore();
    if (!selected || !generation.legacyBridge())
        fail(CoreErrorCode::Unopened, "Choose an adopted Core generation for reviewed relinks");
    return selected;
}

bool changedSinceCapture(CoreStore &core, std::string_view path, const ScanReadWitness &live)
{
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        const auto root = checkedResult(core.fileRoot(path.substr(0, slash ? slash : 1)));
        if (!root) continue;
        const auto file = checkedResult(core.filePlacement(root->root, path.substr(slash + 1)));
        if (file && file->present && !file->pending && file->captured
            && !scanWitnessMatchesPersisted(*file->captured, live)) return true;
    }
    return false;
}

std::optional<std::vector<std::string>> relinkRoots(const StoreGeneration &generation)
{
    const auto library = generation.library(false).path();
    StorePaths::checkDatabase(library, StorePaths::absolute(generation.runtimeProfile().data), true);
    const auto path = StorePaths::absolute(library);
    const auto wal = path.native() + "-wal";
    const auto journal = path.native() + "-journal";
    const auto stamp = directMediaWitness(path.native());
    if (!stamp) fail(CoreErrorCode::Unopened, "Cannot open the adopted library's scan roots");
    if (StorePaths::privateFile(journal))
        fail(CoreErrorCode::Busy, "The adopted library requires journal recovery");

    const auto walStamp = StorePaths::privateFile(wal);
    std::optional<std::vector<std::string>> roots(std::in_place);
    constexpr auto select = "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path";
    if (walStamp && walStamp->st_size > 0) {
        if (!StorePaths::privateFile(path.native() + "-shm"))
            fail(CoreErrorCode::Busy, "The adopted library requires WAL recovery");
        const Database config(path, false, true);
        Query enabled(config, select);
        while (enabled.next()) roots->emplace_back(enabled.text(0));
        return roots;
    }

    // A checkpointed WAL database may have no sidecars. Immutable mode reads
    // its main file without opening a WAL, and the stamps fence this read.
    const std::string uri = muzaiten::native::fileUrlFromLocalPath(library) + "?immutable=1";
    sqlite3 *raw = nullptr;
    const int opened = sqlite3_open_v2(uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOFOLLOW, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> config(raw, sqlite3_close_v2);
    if (opened != SQLITE_OK ||
        sqlite3_db_config(config.get(), SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK ||
        sqlite3_exec(config.get(), select, [](void *output, int, char **row, char **) {
            if (row[0]) static_cast<std::vector<std::string> *>(output)->emplace_back(row[0]);
            return 0;
        }, &*roots, nullptr) != SQLITE_OK)
        fail(CoreErrorCode::Storage, "Cannot read the adopted library's scan roots");
    const auto afterWal = StorePaths::privateFile(wal);
    if (directMediaWitness(path.native()) != stamp || (afterWal && afterWal->st_size > 0) ||
        StorePaths::privateFile(journal))
        fail(CoreErrorCode::Busy, "The adopted library's scan roots changed during preview");
    return roots;
}

RelinkPreview inspectRelinks(const StoreGeneration &generation, bool includeDiffering, const std::function<bool()> &stopped)
{
    const auto selected = relinkCore(generation);
    auto core = checkedResult(CoreStore::open(*selected));
    const auto roots = relinkRoots(generation);

    std::map<std::pair<std::string, std::string>, RelinkReferences> references;
    const auto collect = [&](const Value &body, bool queue) {
        checkCancelled(stopped);
        const auto file = textMember(body, "bound_to");
        const auto recording = textMember(body, "recording");
        const auto *extensions = member(body, "extensions");
        if (textMember(body, "status") != "resolved" || !file.starts_with("file_") ||
            !recording.starts_with("recording_") || !textMember(body, "connection").empty()) return;
        const auto *pin = get<std::string>(member(member(member(extensions, "org.muzaiten"), "queue"), "pinned_release"));
        if (queue && pin && !pin->empty()) return;
        auto &reference = references[{std::string(file), std::string(recording)}];
        if (queue) ++reference.queues;
        else ++reference.playlists;
        reference.legacyOccurrence |= member(extensions, legacyKey) != nullptr;
        if (const auto *display = member(body, "display"); display && std::holds_alternative<std::monostate>(reference.display.data))
            reference.display = decodeRecord(encodeRecord(*display));
    };
    for (const auto &playlist : checkedResult(core.playlists()))
        for (const auto &row : checkedResult(core.playlistOccurrences(textMember(playlist.header, "playlist"))))
            collect(row.body, false);
    if (const auto current = checkedResult(core.currentQueue()))
        for (const auto &row : current->occurrences) collect(row.body, true);
    for (const auto &queue : checkedResult(core.savedQueues()))
        for (const auto &row : queue.occurrences) collect(row.body, true);

    RowId alreadyLinked = 0, absent = 0, diskChanged = 0, excluded = 0;
    PlaybackWitnesses bridge(*selected);
    RelinkPreview result;
    Json rows = Json::array();
    Value::Array digestRows;
    for (const auto &[key, reference] : references) {
        checkCancelled(stopped);
        const auto &[file, recording] = key;
        const auto address = fileLocator(core, file);
        const auto path = localPath(address);
        if (path.empty() || address != locator(path) || !acceptedFileBinding(core, file, recording)) continue;

        std::optional<Value> legacy;
        requireRead(core.visitBridgedLocalFile(file, path, [&](std::string_view subject, const Value &columns) {
            if (subject == recording && textMember(columns, "path") == path && !legacy)
                legacy = decodeRecord(encodeRecord(columns));
        }));
        if (!legacy && !reference.legacyOccurrence) continue;

        bool resolved = bridge.visitOriginal(core, recording, file, roots, [](const auto &) {});
        if (!resolved) {
            checkedResult(core.resolvePlaylistRecording(recording, file, roots, [&](const LocalDirectoryFile &capture) {
                resolved = !LocalCatalogue::representablePath(capture.path).empty();
            }, stopped));
        }
        if (resolved) {
            ++alreadyLinked;
            continue;
        }
        if (!pathEnabled(path, roots)) {
            ++absent;
            continue;
        }
        const auto live = directMediaWitness(path);
        if (!live) {
            ++absent;
            continue;
        }

        const auto integer = [](const Value *value) -> Json {
            if (const auto *positive = get<std::uint64_t>(value); positive && *positive <= std::numeric_limits<RowId>::max())
                return static_cast<int64_t>(*positive);
            if (const auto *negative = get<Negative>(value); negative && negative->argument <= std::numeric_limits<RowId>::max())
                return -1 - static_cast<int64_t>(negative->argument);
            return nullptr;
        };
        const auto columns = legacy ? &*legacy : nullptr;
        const auto legacyBytes = integer(member(columns, "file_size"));
        const auto legacyMtime = integer(member(columns, "file_mtime"));
        auto legacyDuration = integer(member(columns, "duration_ms"));
        if (legacyDuration.is_null()) legacyDuration = integer(member(reference.display, "duration_ms"));
        const auto tag = [&](std::string_view column, std::string_view display) -> std::string {
            auto value = columns ? textMember(*columns, column) : std::string_view{};
            if (value.empty()) value = textMember(reference.display, display);
            return std::string(value);
        };

        bool inspected = false;
        requireRead(core.visitCapturedLocalFile(path, {}, [&](const LocalDirectoryFile &capture) {
            inspected = true;
            if (capture.observed != *live || directMediaWitness(path) != live) {
                ++diskChanged;
                return;
            }
            const auto &signature = live->signature;
            const bool bytesMatch = !legacyBytes.is_null() && nj::getInt64Or(legacyBytes) == signature.size;
            const bool mtimeMatch = !legacyMtime.is_null() && nj::getInt64Or(legacyMtime) == signature.mtimeSeconds;
            const auto previousDuration = nj::getInt64Or(legacyDuration);
            const bool durationMatch = previousDuration <= 0 || capture.durationMs <= 0 ||
                durationsAgree(previousDuration, capture.durationMs);
            const bool compatible = bytesMatch && mtimeMatch && durationMatch;
            if (!compatible && !includeDiffering) {
                ++excluded;
                return;
            }

            const auto displayPath = LocalCatalogue::representablePath(path);
            Track track;
            try {
                track = LocalCatalogue::projectLocalFile(capture, displayPath).first;
            } catch (const AsyncStoreRejection &error) {
                fail(CoreErrorCode::Rejected, error.what());
            }
            rows.push_back(Json{
                {"path", displayPath},
                {"file", file},
                {"recording", recording},
                {"scanner_file", capture.id},
                {"playlist_occurrences", reference.playlists},
                {"queue_occurrences", reference.queues},
                {"legacy_bytes", legacyBytes},
                {"current_bytes", static_cast<int64_t>(signature.size)},
                {"bytes_match", bytesMatch},
                {"legacy_mtime", legacyMtime},
                {"current_mtime", static_cast<int64_t>(signature.mtimeSeconds)},
                {"mtime_match", mtimeMatch},
                {"legacy_duration_ms", legacyDuration},
                {"current_duration_ms", static_cast<int64_t>(capture.durationMs)},
                {"duration_match", durationMatch},
                {"legacy_title", tag("title", "title")},
                {"current_title", track.title},
                {"legacy_artist", tag("artist_name", "artist")},
                {"current_artist", track.artistName},
                {"legacy_album", tag("album_title", "album")},
                {"current_album", track.albumTitle},
                {"classification", compatible ? "compatible" : "metadata_differs"},
            });
            result.candidates.push_back({file, recording, path, *live, capture.durationMs});
            digestRows.push_back(array({text(file), text(recording), text(path), Value{live->device}, Value{live->inode},
                number(signature.size), number(signature.mtimeSeconds), number(*signature.mtimeNanoseconds),
                number(live->ctimeSeconds), number(live->ctimeNanoseconds), number(capture.durationMs)}));
        }));
        if (!inspected) {
            if (changedSinceCapture(core, path, *live)) ++diskChanged;
            else ++absent;
        }
    }
    result.digest = hex(valueDigest(Value{std::move(digestRows)}));
    const auto eligibleCount = static_cast<int64_t>(rows.size());
    result.report = Json{
        {"schema", "muzaiten-legacy-relink/1"},
        {"review_digest", result.digest},
        {"include_differing", includeDiffering},
        {"candidates", std::move(rows)},
        {"summary", Json{
            {"eligible", eligibleCount},
            {"already_linked", alreadyLinked},
            {"absent_or_unscanned", absent},
            {"disk_changed", diskChanged},
            {"differing_excluded", excluded},
        }},
    };
    return result;
}

void staleRelink()
{
    fail(CoreErrorCode::StaleRevision, "Reviewed relink candidates changed; run relink-preview again");
}

void publishRelinks(const std::filesystem::path &state, const RelinkPreview &preview, const std::function<bool()> &stopped)
{
    const auto target = state / playbackWitnessName;
    const auto existing = readPlaybackWitnesses(target);
    if (existing) validatePlaybackWitnesses(*existing);
    std::string stageTemplate = (state / "relink-stage.XXXXXX").string();
    const int stageFd = ::mkostemp(stageTemplate.data(), O_CLOEXEC);
    if (stageFd < 0 || ::fchmod(stageFd, 0600) != 0) {
        if (stageFd >= 0) {
            ::close(stageFd);
            ::unlink(stageTemplate.c_str());
        }
        fail(CoreErrorCode::Storage, "Cannot stage reviewed playback witnesses");
    }
    bool keepStaged = false;
    const auto cleanupStage = muzaiten::native::makeScopeGuard([&] {
        ::close(stageFd);
        if (!keepStaged) ::unlink(stageTemplate.c_str());
    });
    const std::filesystem::path staged(stageTemplate);
    {
        const Database output(staged, true);
        if (existing) {
            auto *backup = sqlite3_backup_init(output.get(), "main", existing->get(), "main");
            if (!backup) fail(CoreErrorCode::Storage, "Cannot copy the existing playback witness database");
            const int copied = sqlite3_backup_step(backup, -1);
            const int finished = sqlite3_backup_finish(backup);
            if (copied != SQLITE_DONE) output.check(copied);
            output.check(finished);
        }
        output.exec(("PRAGMA journal_mode=DELETE; PRAGMA synchronous=FULL; PRAGMA application_id=1297763408; "
                     "CREATE TABLE IF NOT EXISTS " + std::string(reviewedWitnessTableBody)).c_str());
        Transaction transaction(output);
        const auto reviewedAt = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto digest = preview.digest;
        for (const auto &candidate : preview.candidates) {
            checkCancelled(stopped);
            const auto &witness = candidate.witness;
            write(output, R"(INSERT INTO reviewed_witness VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)
                ON CONFLICT(file,recording) DO UPDATE SET path=excluded.path,device=excluded.device,inode=excluded.inode,
                bytes=excluded.bytes,mtime=excluded.mtime,mtime_ns=excluded.mtime_ns,ctime=excluded.ctime,
                ctime_ns=excluded.ctime_ns,duration=excluded.duration,reviewed_at=excluded.reviewed_at,
                review_digest=excluded.review_digest)", candidate.file, candidate.recording, candidate.path,
                std::to_string(witness.device), std::to_string(witness.inode), witness.signature.size,
                witness.signature.mtimeSeconds, *witness.signature.mtimeNanoseconds, witness.ctimeSeconds,
                witness.ctimeNanoseconds, candidate.duration, reviewedAt, digest);
        }
        transaction.commit();
    }
    if (::fsync(stageFd) != 0) fail(CoreErrorCode::Storage, "Cannot sync staged playback witnesses");
    for (const auto &candidate : preview.candidates)
        if (directMediaWitness(candidate.path) != candidate.witness) staleRelink();
    checkCancelled(stopped);

    const int parent = ::open(state.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (parent < 0) fail(CoreErrorCode::Storage, "Cannot open playback witness directory");
    const bool published = ::renameat(parent, staged.filename().c_str(), parent, playbackWitnessName) == 0;
    const bool synced = published && ::fsync(parent) == 0;
    ::close(parent);
    if (!published) fail(CoreErrorCode::Storage, "Cannot publish reviewed playback witnesses");
    keepStaged = true;
    if (!synced) fail(CoreErrorCode::Storage, "Reviewed playback witnesses were published but the directory could not be synced");
}

} // namespace

CoreResult<Json> previewLegacyRelink(const StoreGeneration &generation, bool includeDiffering,
    const std::function<bool()> &stopped)
{
    return storeResult([&] { return inspectRelinks(generation, includeDiffering, stopped).report; });
}

CoreResult<Json> confirmLegacyRelink(const StoreGeneration &generation, const std::string &digest,
    bool includeDiffering, const std::function<bool()> &stopped)
{
    return storeResult([&] {
        if (!isHex64CaseInsensitive(digest)) fail(CoreErrorCode::Rejected, "Enter the 64-digit review digest from relink-preview");
        relinkCore(generation);
        const auto lockPath = IpcSocket::lockPath(generation.profile().state);
        StorePaths::privateFile(StorePaths::absolute(lockPath));
        muzaiten::native::LockFile lock{std::filesystem::path(lockPath)};
        lock.setKernelOwnership();
        if (!lock.tryLock()) fail(CoreErrorCode::Busy, "Muzaiten or an offline owner holds the profile lock");

        const auto state = StorePaths::absolute(generation.runtimeProfile().state);
        if (const auto existing = readPlaybackWitnesses(state / playbackWitnessName))
            validatePlaybackWitnesses(*existing);

        auto preview = inspectRelinks(generation, includeDiffering, stopped);
        if (preview.digest != muzaiten::native::toLowerAscii(digest)) staleRelink();
        if (!preview.candidates.empty())
            publishRelinks(state, preview, stopped);
        preview.report["confirmed"] = static_cast<int64_t>(preview.candidates.size());
        return preview.report;
    });
}

CoreResult<LegacyIdentityReconciliationPlan> planLegacyIdentityReconciliation(
    const CorePath &corePath, const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<bool()> &stopped)
{
    return storeResult([&]() -> LegacyIdentityReconciliationPlan {
        checkCancelled(stopped);
        LegacyIdentityReconciliationPlan plan;
        if (!enabledRoots || enabledRoots->empty()) return plan;
        plan.enabledRoots = *enabledRoots;
        std::ranges::sort(plan.enabledRoots);
        const auto dupRoots = std::ranges::unique(plan.enabledRoots);
        plan.enabledRoots.erase(dupRoots.begin(), dupRoots.end());

        const auto &profile = corePath.profilePaths();
        const auto anchor = StoreGeneration::legacyAdoptionAnchor(profile, corePath.generationId().text());
        if (anchor.empty()) return plan;
        const auto state = StorePaths::absolute(
            (std::filesystem::path(profile.data) / "generations" / anchor / "bridge-runtime" / "state").string());
        const auto witnesses = readPlaybackWitnesses(state / playbackWitnessName);
        if (!witnesses) return plan;
        validatePlaybackWitnessSchema(*witnesses);
        // Only unmodified original adoption witnesses establish recording identity.
        // Reviewed playback relinks authorize playback without merging recordings.
        if (!hasTable(*witnesses, "witness")) return plan;

        auto core = checkedResult(CoreStore::open(corePath));
        const auto installation = checkedResult(core.installation());
        plan.frontier = installation.frontier;
        plan.at = std::max<std::int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

        std::set<std::pair<std::string, std::string>> seenWitnesses;
        std::set<std::pair<std::string, std::string>> plannedPairs;
        Query rows(*witnesses,
            "SELECT file,recording,path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration "
            "FROM witness ORDER BY file,recording");
        while (rows.next()) {
            checkCancelled(stopped);
            const auto fileL = std::string(rows.text(0));
            const auto recordingL = std::string(rows.text(1));
            if (!seenWitnesses.emplace(fileL, recordingL).second) continue;
            ++plan.counts.checked;
            const auto path = std::string(rows.text(2));
            if (!fileL.starts_with("file_") || !recordingL.starts_with("recording_") || path.empty()) {
                ++plan.counts.skipped;
                continue;
            }
            if (!pathEnabled(path, enabledRoots)) {
                ++plan.counts.skipped;
                continue;
            }
            const auto witness = storedFileWitness(rows, 3,
                {rows.integer(7), rows.integer(8), static_cast<int>(rows.integer(9))});
            if (!witness) {
                ++plan.counts.skipped;
                continue;
            }
            const auto live = directMediaWitness(path);
            if (!live || !scanWitnessMatchesPersisted(*witness, *live)) {
                ++plan.counts.skipped;
                continue;
            }
            const auto duration = rows.integer(10);
            struct MatchedCapture {
                std::string file;
                std::string recording;
            };
            std::optional<MatchedCapture> matchedCapture;
            requireRead(core.visitCapturedLocalFile(path, *witness, [&](const LocalDirectoryFile &capture) {
                if (matchedCapture) return;
                if (duration > 0 && !durationsAgree(duration, capture.durationMs)) return;
                if (!capture.id.starts_with("file_") || !capture.recording.starts_with("recording_")) return;
                matchedCapture = MatchedCapture{std::string(capture.id), std::string(capture.recording)};
            }, *live));
            if (!matchedCapture || matchedCapture->file == fileL
                || !acceptedFileBinding(core, fileL, recordingL)
                || !acceptedFileBinding(core, matchedCapture->file, matchedCapture->recording)
                || fileLocator(core, fileL) != locator(path)) {
                ++plan.counts.skipped;
                continue;
            }
            ++plan.counts.matched;
            if (matchedCapture->recording == recordingL) {
                ++plan.counts.alreadyLinked;
                continue;
            }
            const auto [first, second] = std::minmax(matchedCapture->recording, recordingL);
            const auto group = checkedResult(core.canonical(AliasRelation::SameAs, first));
            if (std::ranges::binary_search(group.members, second)) {
                ++plan.counts.alreadyLinked;
                continue;
            }
            const auto forward = checkedResult(core.linkHeads({first, "same-as", EntityTarget{second}}));
            const auto reverse = checkedResult(core.linkHeads({second, "same-as", EntityTarget{first}}));
            if ((forward.state == LinkState::Accepted && !forward.negative)
                || (reverse.state == LinkState::Accepted && !reverse.negative)) {
                ++plan.counts.alreadyLinked;
                continue;
            }
            // Any standing head (candidate, rejected, retracted, or conflicted)
            // blocks automatic admission so reconciliation never creates conflicts
            // or overrides standing decisions.
            if (!forward.heads.ids.empty() || forward.negative || forward.state != LinkState::Inactive
                || !reverse.heads.ids.empty() || reverse.negative || reverse.state != LinkState::Inactive) {
                ++plan.counts.skipped;
                continue;
            }
            if (!plannedPairs.emplace(first, second).second) {
                ++plan.counts.alreadyLinked;
                continue;
            }
            const auto current = checkedResult(core.currentFileCapture(matchedCapture->file));
            if (!current || current->recording != matchedCapture->recording
                || !scanWitnessMatchesPersisted(*witness, current->witness)
                || !current->evidence.starts_with("evidence_")) {
                plannedPairs.erase({first, second});
                ++plan.counts.skipped;
                continue;
            }
            const auto heldEvidence = checkedResult(core.find(current->evidence));
            if (!heldEvidence || heldEvidence->kind != "evidence") {
                plannedPairs.erase({first, second});
                ++plan.counts.skipped;
                continue;
            }
            plan.links.push_back(LegacyIdentityLinkProof{
                fileL,
                recordingL,
                matchedCapture->file,
                matchedCapture->recording,
                current->evidence,
                path,
                *witness,
                duration > 0 ? duration : 0,
            });
            ++plan.counts.linked;
        }
        return plan;
    });
}

CoreResult<LegacyIdentityReconciliationCounts> reconcileLegacyIdentities(
    const StoreGeneration &generation, const std::function<bool()> &stopped)
{
    return storeResult([&]() -> LegacyIdentityReconciliationCounts {
        checkCancelled(stopped);
        const auto selected = generation.selectedHistory();
        if (!selected || !generation.legacyBridge())
            fail(CoreErrorCode::Unopened, "Choose an adopted Core generation to reconcile legacy identities");

        constexpr int maxAttempts = 3;
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        CoreResult<LegacyIdentityReconciliationCounts> outcome = std::unexpected(
            CoreError{CoreErrorCode::Unopened, "Core writer is unavailable"});

        struct ReconcileDriver : std::enable_shared_from_this<ReconcileDriver> {
            DomainCoordinator *owner = nullptr;
            muzaiten::native::EventLoop *loop = nullptr;
            CoreResult<LegacyIdentityReconciliationCounts> *outcome = nullptr;
            const StoreGeneration *generation = nullptr;
            CorePath corePath;
            const std::function<bool()> *stopped = nullptr;
            int attemptsLeft = maxAttempts;
            std::int64_t committedLinked = 0;
            std::uint64_t expectedFrontier = 0;
            std::int64_t at = 0;
            std::vector<std::string> enabledRoots;
            LegacyIdentityReconciliationCounts counts;
            std::vector<LegacyIdentityLinkProof> links;
            std::size_t offset = 0;
            bool finished = false;

            ReconcileDriver(DomainCoordinator *ownerIn, muzaiten::native::EventLoop *loopIn,
                CoreResult<LegacyIdentityReconciliationCounts> *outcomeIn,
                const StoreGeneration *generationIn, CorePath corePathIn,
                const std::function<bool()> *stoppedIn)
                : owner(ownerIn), loop(loopIn), outcome(outcomeIn), generation(generationIn),
                  corePath(std::move(corePathIn)), stopped(stoppedIn) {}

            void complete(CoreResult<LegacyIdentityReconciliationCounts> result)
            {
                if (finished) return;
                finished = true;
                *outcome = std::move(result);
                muzaiten::native::EventLoop *targetLoop = loop;
                owner->close([targetLoop] { targetLoop->quit(); });
            }

            void startAttempt()
            {
                if (stopped && *stopped && (*stopped)()) {
                    complete(std::unexpected(
                        CoreError{CoreErrorCode::Cancelled, "Legacy identity reconciliation cancelled"}));
                    return;
                }
                --attemptsLeft;
                auto roots = storeResult([this] { return relinkRoots(*generation); });
                if (!roots) {
                    complete(std::unexpected(roots.error()));
                    return;
                }
                auto planned = planLegacyIdentityReconciliation(
                    corePath, *roots, stopped ? *stopped : std::function<bool()>{});
                if (!planned) {
                    complete(std::unexpected(planned.error()));
                    return;
                }
                expectedFrontier = planned->frontier;
                at = planned->at;
                enabledRoots = std::move(planned->enabledRoots);
                counts = planned->counts;
                if (committedLinked > 0) {
                    const auto prior = std::min(counts.alreadyLinked, committedLinked);
                    counts.alreadyLinked -= prior;
                }
                counts.linked = committedLinked;
                links = std::move(planned->links);
                offset = 0;
                if (links.empty()) {
                    complete(counts);
                    return;
                }
                submitNext();
            }

            void submitNext()
            {
                if (stopped && *stopped && (*stopped)()) {
                    complete(std::unexpected(
                        CoreError{CoreErrorCode::Cancelled, "Legacy identity reconciliation cancelled"}));
                    return;
                }
                if (offset >= links.size()) {
                    auto finalCounts = counts;
                    finalCounts.linked = committedLinked;
                    complete(finalCounts);
                    return;
                }
                const auto count = std::min(legacyIdentityReconcileBatchSize, links.size() - offset);
                std::vector<LegacyIdentityLinkProof> chunk;
                chunk.reserve(count);
                for (std::size_t i = 0; i < count; ++i)
                    chunk.push_back(links[offset + i]);
                offset += count;
                CoreCommand command{
                    muzaiten::native::randomUuidV4(),
                    ReconcileLegacyIdentities{enabledRoots, std::move(chunk), at},
                    expectedFrontier};
                auto self = shared_from_this();
                const auto sent = owner->submit({}, std::move(command),
                    [self](CoreResult<CoreCommandOutcome> admitted) {
                        if (!admitted) {
                            if (admitted.error().code == CoreErrorCode::StaleRevision && self->attemptsLeft > 0) {
                                self->startAttempt();
                                return;
                            }
                            self->complete(std::unexpected(admitted.error()));
                            return;
                        }
                        if (admitted->acceptedFrontier)
                            self->expectedFrontier = *admitted->acceptedFrontier;
                        self->committedLinked += static_cast<std::int64_t>(admitted->revisions.size());
                        self->submitNext();
                    });
                if (!sent) complete(std::unexpected(sent.error()));
            }
        };

        std::shared_ptr<ReconcileDriver> driver;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair,
            [&owner, &loop, &outcome, &generation, selected, &stopped, &driver](CoreResult<void> opened) {
                driver = std::make_shared<ReconcileDriver>(
                    &owner, &loop, &outcome, &generation, selected->corePath(), &stopped);
                if (!opened) {
                    driver->complete(std::unexpected(opened.error()));
                    return;
                }
                driver->startAttempt();
            });
        loop.run();
        return checkedResult(std::move(outcome));
    });
}

void stageDeliveryContinuity(const Capture &source, const LegacyPreparation &request, const std::string &runtimeLibrary,
    const StoreFile &deliveryFile, const CaptureOptions &options)
{
    const Database library(StorePaths::absolute(source.path(Store::Library)), false);
    const Database history(StorePaths::absolute(source.path(Store::History)), false);
    const Database runtime(StorePaths::absolute(runtimeLibrary), true);
    const auto registryPath = request.workspace / ".legacy-lineage.sqlite";
    StorePaths::checkDatabase(registryPath.string(), request.workspace, true);
    const Database registry(registryPath, false);
    if (pragma(registry, "PRAGMA application_id") != 1297763394 ||
        !Query(registry, "SELECT 1 FROM legacy_source WHERE identity=?1", request.sourceIdentity).next())
        fail(CoreErrorCode::WrongOwner, "Legacy delivery assignments do not belong to this source");
    const auto setting = [&](const std::string &key) {
        Query query(library, "SELECT value FROM app_settings WHERE key=?1", key);
        return query.next() ? std::string(query.text(0)) : std::string();
    };
    Transaction configuration(runtime);
    const auto saveSetting = [&](const std::string &key, const std::string &value) {
        write(runtime, "INSERT INTO app_settings(key,value,updated_at) VALUES(?1,?2,CURRENT_TIMESTAMP)"
            " ON CONFLICT(key) DO UPDATE SET value=excluded.value", key, value);
    };
    ScrobbleDestinationConfig::save(saveSetting, ScrobbleDestinationConfig::load(setting));
    saveSetting("scrobble.offline", setting("scrobble.offline"));
    const std::string threshold = setting("scrobble.threshold");
    if (!threshold.empty()) {
        saveSetting("scrobble.threshold", threshold);
    }
    runtime.exec("CREATE TABLE IF NOT EXISTS scrobbler_session_routes("
                 "id TEXT PRIMARY KEY, backend TEXT NOT NULL, slot TEXT NOT NULL, account TEXT NOT NULL)");
    if (Query(library, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='scrobbler_session_routes'").next()) {
        Query routes(library, "SELECT id,backend,slot,account FROM scrobbler_session_routes ORDER BY id");
        while (routes.next()) {
            checkCancelled(options.stopped);
            write(runtime, "INSERT INTO scrobbler_session_routes VALUES(?1,?2,?3,?4) ON CONFLICT(id) DO NOTHING",
                routes.text(0), routes.text(1), routes.text(2), routes.text(3));
        }
    }
    configuration.commit();

    ScrobbleDeliveryStore delivery({deliveryFile, ScrobbleDeliveryStore::legacyGeneration});
    if (!delivery.isOpen() || !delivery.beginBatch())
        fail(CoreErrorCode::Storage, "Cannot open the private legacy delivery ledger");
    const auto seed = [&](const Query &rows, const std::string &destination, bool sent) {
        checkCancelled(options.stopped);
        Query assignment(registry, "SELECT id FROM assigned WHERE kind='listen' AND coordinate=?1",
            coordinate("listen", rows.integer(0)));
        if (!assignment.next()) fail(CoreErrorCode::WrongOwner, "A delivery has no assigned local listen");
        const auto track = ListenHistoryStore::trackFromSnapshot(jsonObject(rows.text(2)));
        if (!delivery.seedLegacy(rows.integer(0), rows.integer(1), track, destination, sent))
            fail(CoreErrorCode::Storage, "Cannot record a legacy delivery obligation");
        if (!delivery.setMetaValue("listen/" + std::string(assignment.text(0)),
                "legacy:" + std::to_string(rows.integer(0))))
            fail(CoreErrorCode::Storage, "Cannot record the legacy delivery's local listen");
    };
    Query observed(history, "SELECT l.id,l.listened_at,l.track_json,d.destination_id,d.sent"
        " FROM listen_deliveries d JOIN listens l ON l.id=d.listen_id ORDER BY l.id,d.destination_id");
    while (observed.next()) seed(observed, std::string(observed.text(3)), observed.integer(4) != 0);
    if (!Query(history, "SELECT 1 FROM meta WHERE key='deliveriesMigratedFromLegacyFlags'").next()) {
        for (const auto &[destination, flag] : {std::pair{"lastfm", "lastfm"}, {"listenbrainz", "listenbrainz"}}) {
            Query rows(history, std::string("SELECT l.id,l.listened_at,l.track_json,l.sent_") + flag +
                " FROM listens l WHERE l.owed_" + flag + " AND NOT EXISTS(SELECT 1 FROM listen_deliveries d"
                " WHERE d.listen_id=l.id AND d.destination_id=?1)", std::string_view(destination));
            while (rows.next()) seed(rows, std::string(destination), rows.integer(3) != 0);
        }
    }
    if (!delivery.setMetaValue("source", source.originIdentity()) || !delivery.commitBatch())
        fail(CoreErrorCode::Storage, "Cannot commit the private legacy delivery ledger");
}

} // namespace LegacySource
