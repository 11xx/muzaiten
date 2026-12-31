#include "domain/FileCapturesSql.h"
#include "domain/FilePlacementsSql.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/FileContentProof.h"

#include "domain/CoreGraph.h"
#include "musicdata/TypeId.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <sys/stat.h>

namespace muzaiten::domain::detail {
namespace {

RowId nextVersion(RowId value)
{
    if (value == std::numeric_limits<RowId>::max())
        fail(CoreErrorCode::ResourceRefused, "File placement version exhausted");
    return value + 1;
}

FilePlacement placement(const Query &row, bool withWitness)
{
    ScanFileSignature signature{row.integer(3), row.integer(4), std::nullopt};
    if (!row.null(5)) signature.mtimeNanoseconds = static_cast<int>(row.integer(5));
    const auto failState = row.integer(8);
    FilePlacement file{std::string(row.text(0)), {std::string(row.text(1)), row.integer(2)}, signature,
        row.integer(6) != 0, row.integer(7) != 0, failState != 0, std::nullopt, failState != 0, failState == 2};
    if (withWitness) {
        if (!row.null(9)) {
            const ScanFileSignature captured{row.integer(13), row.integer(14), static_cast<int>(row.integer(15))};
            file.captured = storedFileWitness(row, 9, captured);
        } else if (!row.null(13)) {
            if (!file.failedCurrent) file.retry = true;
        }
        if (row.integer(16) && !file.failedCurrent) file.retry = true;
    }
    return file;
}

// ops_file_locator also holds bridged files, whose locator is a file URL. A
// scanned file has its plain path there.
constexpr std::string_view unplacedFile = R"(instr(f.body,CAST('file://' AS BLOB))=0
    AND NOT EXISTS(SELECT 1 FROM ops_file_placement placed WHERE placed.file_rid=f.rid)
    AND NOT EXISTS(SELECT 1 FROM ops_adhoc_file loose WHERE loose.file_rid=f.rid))";

// Only a library with an earlier writer can hold files without a placement.
bool holdsEarlierWriter(const Database &db)
{
    return Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next()
        && Query(db, "SELECT 1 FROM principal_trust WHERE basis='predecessor' LIMIT 1").next();
}

// Makes the paths of restored files searchable before a folder is compared.
void indexUnplacedFiles(const Database &db)
{
    if (!holdsEarlierWriter(db)) return;
    const auto sql = R"(SELECT f.rid,f.body FROM entity e JOIN record f ON f.rid=e.rid
        WHERE e.kind='file' AND NOT EXISTS(SELECT 1 FROM ops_file_locator l WHERE l.file_rid=e.rid)
        AND EXISTS(SELECT 1 FROM link_key k WHERE k.from_rid=e.rid AND k.relation='file-of' AND k.state=3)
        AND )" + std::string(unplacedFile);
    std::vector<std::pair<RowId, std::string>> found;
    Query files(db, sql);
    while (files.next()) {
        auto path = std::string(musicdata::textMember(musicdata::decodeRecord(files.bytes(1)), "locator"));
        if (path.starts_with('/') && !path.starts_with("//")) found.emplace_back(files.integer(0), std::move(path));
    }
    for (const auto &[file, path] : found)
        write(db, "INSERT INTO ops_file_locator VALUES(?1,?2)", file, path);
}

FilePlacementHandle assignPlacement(const Database &db, RowId root, std::string_view path,
    const ScanFileSignature &signature)
{
    const auto file = musicdata::TypeId::mint("file").format();
    if (identityRow(db, file)) fail(CoreErrorCode::Rejected, "WRITE-ID-COLLISION");
    write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'file')", file);
    write(db, R"(INSERT INTO ops_file_placement(root,relative_path,file_rid,version,
        byte_size,mtime_seconds,mtime_nanoseconds,present,pending) VALUES(?1,?2,?3,1,?4,?5,?6,1,1))",
        root, path, db.inserted(), signature.size, signature.mtimeSeconds, signature.mtimeNanoseconds);
    return {file, 1};
}

// Whether this installation adopted an older library.
bool adoptedLibrary(const Database &db)
{
    return Query(db, "SELECT 1 FROM principal_trust WHERE basis='predecessor' LIMIT 1").next();
}

// Carried files whose recorded place may be stale. A new path takes over such a
// file when the recorded place is empty and size and time point to one file.
// The read that follows still compares the audio.
class MovedCarriedFiles {
public:
    explicit MovedCarriedFiles(const Database &db) : db(db) {}

    std::optional<FilePlacementHandle> claim(RowId root, std::string_view path, const ScanFileSignature &signature)
    {
        if (!files) load();
        const auto key = std::pair{signature.size, signature.mtimeSeconds};
        std::vector<Files::iterator> gone;
        const auto [first, last] = files->equal_range(key);
        for (auto it = first; it != last; ++it)
            if (vacated(it->second)) gone.push_back(it);
        if (gone.size() > 1) {
            const auto name = [](std::string_view place) { return place.substr(place.rfind('/') + 1); };
            std::erase_if(gone, [&](const auto &it) { return name(it->second.relative) != name(path); });
        }
        if (gone.size() != 1) return {};
        const auto file = gone.front()->second;
        files->erase(gone.front());
        const FilePlacementHandle handle{file.id, nextVersion(file.version)};
        write(db, R"(UPDATE ops_file_placement SET root=?2,relative_path=?3,version=?4,byte_size=?5,mtime_seconds=?6,
            mtime_nanoseconds=?7,present=1,pending=1 WHERE file_rid=?1)", file.row, root, path, handle.version,
            signature.size, signature.mtimeSeconds, signature.mtimeNanoseconds);
        write(db, "DELETE FROM ops_file_failure WHERE file_rid=?1", file.row);
        write(db, "DELETE FROM ops_binding_loss WHERE file_rid=?1", file.row);
        return handle;
    }

private:
    struct File {
        RowId row, version;
        std::string id, root, relative;
    };
    using Files = std::multimap<std::pair<std::int64_t, std::int64_t>, File>;

    void load()
    {
        files.emplace();
        // A carried file no scan has seen is the only placement without
        // nanoseconds, so the narrow placement rows find it.
        Query rows(db, R"(SELECT p.byte_size,p.mtime_seconds,p.file_rid,p.version,i.public_id,r.absolute_path,p.relative_path
            FROM ops_file_placement p CROSS JOIN ops_file_capture c ON c.file_rid=p.file_rid
            JOIN identity i ON i.rid=p.file_rid JOIN ops_file_root r ON r.root=p.root
            WHERE p.mtime_nanoseconds IS NULL AND c.observed_at=0)");
        while (rows.next())
            files->emplace(std::pair{rows.integer(0), rows.integer(1)}, File{rows.integer(2), rows.integer(3),
                std::string(rows.text(4)), std::string(rows.text(5)), std::string(rows.text(6))});
    }

    // An absent drive leaves its folder missing or empty, which says nothing about a move.
    static bool vacated(const File &file)
    {
        struct stat info {};
        const auto path = file.root + (file.root == "/" ? "" : "/") + file.relative;
        if (lstat(path.c_str(), &info) == 0 || (errno != ENOENT && errno != ENOTDIR)) return false;
        std::error_code error;
        const std::filesystem::directory_iterator entries(file.root, error);
        return !error && entries != std::filesystem::directory_iterator{};
    }

    const Database &db;
    std::optional<Files> files;
};

void checkChange(const ScanFileChange &change)
{
    checkScanPath(change.relativePath, false);
    if (change.expectedVersion && *change.expectedVersion <= 0)
        fail(CoreErrorCode::Rejected, "Invalid file placement version");
    if (!change.signature) {
        if (!change.expectedVersion || change.reread) fail(CoreErrorCode::Rejected, "Invalid disappearance");
        return;
    }
    const auto &signature = *change.signature;
    if (signature.size < 0 || (signature.mtimeNanoseconds
        && (*signature.mtimeNanoseconds < 0 || *signature.mtimeNanoseconds >= 1'000'000'000)))
        fail(CoreErrorCode::Rejected, "Invalid file signature");
}

}

void checkScanPath(std::string_view path, bool absolute)
{
    if (path.size() > maxScanPathBytes)
        fail(CoreErrorCode::ResourceRefused, "Scan path exceeds the byte limit");
    if (absolute && path == "/") return;
    if (path.empty() || (path.front() == '/') != absolute || path.back() == '/'
        || path.find('\0') != path.npos)
        fail(CoreErrorCode::Rejected, "Invalid scan path");
    if (absolute) path.remove_prefix(1);
    while (true) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..")
            fail(CoreErrorCode::Rejected, "Invalid scan path component");
        if (slash == path.npos) break;
        path.remove_prefix(slash + 1);
    }
}

std::optional<FileScanToken> findFileRoot(const Database &db, std::string_view absoluteRoot)
{
    Query row(db, R"(SELECT root,epoch,(SELECT local_generation FROM core_meta WHERE singleton=1)
        FROM ops_file_root WHERE absolute_path=?1)", absoluteRoot);
    if (!row.next()) return {};
    return FileScanToken{row.integer(0), row.integer(1), std::string(row.text(2))};
}

FileScanToken beginFileScan(const Database &db, const BeginFileScan &command)
{
    checkScanPath(command.absoluteRoot, true);
    indexUnplacedFiles(db);
    if (auto existing = findFileRoot(db, command.absoluteRoot)) {
        existing->epoch = nextVersion(existing->epoch);
        write(db, "UPDATE ops_file_root SET epoch=?2 WHERE root=?1", existing->root, existing->epoch);
        return *existing;
    }
    write(db, "INSERT INTO ops_file_root(absolute_path,epoch) VALUES(?1,1)", command.absoluteRoot);
    return {db.inserted(), 1, readInstallation(db).localGeneration};
}

namespace {

std::string placementSelect(const Database &db, bool captureSchema, bool withWitness)
{
    std::string sql = R"(SELECT p.relative_path,i.public_id,p.version,p.byte_size,p.mtime_seconds,
        p.mtime_nanoseconds,p.present,p.pending,)";
    if (captureSchema)
        sql += "COALESCE((SELECT CASE WHEN f.version=p.version THEN 2 ELSE 1 END"
               " FROM ops_file_failure f WHERE f.file_rid=p.file_rid), 0)";
    else
        sql += "0";
    if (withWitness)
        sql += ",w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,"
               "c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,";
    if (withWitness && holdsEarlierWriter(db))
        sql += "(c.file_rid IS NOT NULL AND EXISTS(SELECT 1 FROM ops_file_root r JOIN ops_file_locator l"
               " ON l.native_path=rtrim(r.absolute_path,'/')||'/'||p.relative_path"
               " JOIN record f ON f.rid=l.file_rid WHERE r.root=p.root AND " + std::string(unplacedFile) + "))";
    else if (withWitness)
        sql += "0";
    sql += " FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid";
    if (withWitness)
        sql += " LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid"
               " LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version";
    sql += " WHERE p.root=?1";
    return sql;
}

}

std::optional<FilePlacement> readFilePlacement(const Database &db, RowId root, std::string_view relativePath,
    bool captureSchema, bool withWitness)
{
    Query row(db, placementSelect(db, captureSchema, withWitness) + " AND p.relative_path=?2", root, relativePath);
    if (!row.next()) return {};
    return placement(row, withWitness);
}

std::optional<ScanReadWitness> storedFileWitness(const Query &row, int first, const ScanFileSignature &signature)
{
    if (row.null(first)) return std::nullopt;
    const auto number = [&](int column) {
        const auto text = row.text(column);
        std::uint64_t value{};
        if (text.empty()) fail(CoreErrorCode::Storage, "Incomplete native file witness");
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            fail(CoreErrorCode::Storage, "Invalid native file witness");
        return value;
    };
    return ScanReadWitness{signature, number(first), number(first + 1), row.integer(first + 2),
        static_cast<int>(row.integer(first + 3))};
}

std::vector<FilePlacement> readFilePlacements(const Database &db, RowId root, std::string_view after,
    unsigned limit, FilePlacementFilter filter, bool captureSchema, bool withWitness)
{
    auto sql = placementSelect(db, captureSchema, withWitness) + " AND p.relative_path>?2";
    if (filter == FilePlacementFilter::Pending)
        sql += " AND p.present=1 AND p.pending=1";
    sql += " ORDER BY p.relative_path LIMIT ?3";
    Query rows(db, sql, root, after, limit);
    std::vector<FilePlacement> result;
    while (rows.next()) result.push_back(placement(rows, withWitness));
    return result;
}

namespace {

constexpr std::string_view pendingColumns = R"(SELECT p.root,r.epoch,r.absolute_path,p.relative_path,
    i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds
    FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root
    JOIN identity i ON i.rid=p.file_rid WHERE p.present=1 AND p.pending=1 AND )";

PendingFileRead pendingRead(const Query &row, std::string_view generation)
{
    auto path = std::string(row.text(2));
    if (path != "/") path += '/';
    path += row.text(3);
    return {{{row.integer(0), row.integer(1), std::string(generation)}, std::string(row.text(3)),
        {std::string(row.text(4)), row.integer(5)}, {row.integer(6), row.integer(7),
            row.null(8) ? std::nullopt : std::optional(static_cast<int>(row.integer(8)))}}, std::move(path)};
}

std::string prefixEnd(std::string prefix)
{
    // Every range prefix ends in a directory separator.
    prefix.back() = '0';
    return prefix;
}

}

std::vector<PendingFileRead> pendingFileReads(const Database &db, std::string_view directory, unsigned limit)
{
    std::vector<PendingFileRead> result;
    const auto generation = readInstallation(db).localGeneration;
    const auto collect = [&](Query &rows) {
        while (rows.next()) result.push_back(pendingRead(rows, generation));
    };
    if (directory.empty() || directory == "/") {
        const auto sql = std::string(pendingColumns) + "p.root>0 ORDER BY p.root,p.relative_path LIMIT ?1";
        Query rows(db, sql.c_str(), limit);
        collect(rows);
        return result;
    }

    std::string within = std::string(directory) + '/';
    const auto childrenSql = std::string(pendingColumns) + R"(p.root=?1 AND p.relative_path>=?2
        AND p.relative_path<?3 ORDER BY p.relative_path LIMIT ?4)";
    auto ancestor = directory;
    for (;;) {
        if (const auto root = findFileRoot(db, ancestor)) {
            const auto prefix = ancestor == directory ? std::string_view{} :
                std::string_view(within).substr(ancestor.size() + (ancestor != "/"));

            const auto allSql = std::string(pendingColumns) + "p.root=?1 ORDER BY p.relative_path LIMIT ?2";
            if (prefix.empty()) {
                Query rows(db, allSql.c_str(), root->root, limit - result.size());
                collect(rows);
            } else {
                Query rows(db, childrenSql.c_str(), root->root, prefix, prefixEnd(std::string(prefix)), limit - result.size());
                collect(rows);
            }
            if (result.size() >= limit) return result;
        }
        if (ancestor == "/") break;
        const auto slash = ancestor.rfind('/');
        ancestor = ancestor.substr(0, std::max<std::size_t>(slash, 1));
    }

    // Roots configured strictly below this directory form a literal path range.
    // Seek those roots before joining their pending index.
    constexpr auto descendantSql = R"(SELECT p.root,r.epoch,r.absolute_path,p.relative_path,
        i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds
        FROM ops_file_root r CROSS JOIN ops_file_placement p INDEXED BY ops_file_pending ON p.root=r.root
        JOIN identity i ON i.rid=p.file_rid WHERE p.present=1 AND p.pending=1
        AND r.absolute_path>=?1 AND r.absolute_path<?2 LIMIT ?3)";
    Query descendants(db, descendantSql, within, prefixEnd(within), limit - result.size());
    collect(descendants);
    return result;
}

std::optional<PendingFileRead> pendingFileRead(const Database &db, std::string_view path)
{
    const auto sql = std::string(pendingColumns) + "p.root=?1 AND p.relative_path=?2";
    auto ancestor = path;
    while (ancestor != "/") {
        const auto slash = ancestor.rfind('/');
        ancestor = ancestor.substr(0, std::max<std::size_t>(slash, 1));
        if (const auto root = findFileRoot(db, ancestor)) {
            Query row(db, sql.c_str(), root->root, path.substr(ancestor.size() + (ancestor != "/")));
            if (row.next()) return pendingRead(row, root->generation);
        }
    }
    return {};
}

std::vector<UnplacedFile> unplacedFilesAt(const Database &db, std::string_view absolutePath)
{
    std::vector<UnplacedFile> result;
    if (!holdsEarlierWriter(db)) return result;
    const auto sql = R"(SELECT f.rid,i.public_id,f.body FROM ops_file_locator l
        JOIN record f ON f.rid=l.file_rid JOIN identity i ON i.rid=f.rid
        WHERE l.native_path IN (?1,'/'||?1) AND )" + std::string(unplacedFile) + " ORDER BY f.rid";
    Query files(db, sql, absolutePath);
    while (files.next())
        result.push_back({files.integer(0), std::string(files.text(1)), musicdata::decodeRecord(files.bytes(2))});
    return result;
}

void keepUnplacedFile(const Database &db, RowId file)
{
    // A scanned path never starts with two slashes, so the second one hides
    // the record from the comparison of a folder with its placements.
    write(db, "UPDATE ops_file_locator SET native_path='/'||native_path WHERE file_rid=?1 AND native_path NOT LIKE '//%'",
        file);
}

void forgetUnplacedFile(const Database &db, RowId file)
{
    write(db, "DELETE FROM ops_file_locator WHERE file_rid=?1", file);
}

int pendingFileCount(const Database &db)
{
    Query row(db, "SELECT COUNT(*) FROM ops_file_placement WHERE present=1 AND pending=1");
    if (!row.next()) return 0;
    return static_cast<int>(std::clamp<RowId>(row.integer(0), 0, std::numeric_limits<int>::max()));
}

bool clearPendingFileCaptures(const Database &db, std::vector<std::string> &playable,
    const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Clear pending file captures cancelled");
    Query page(db, R"(SELECT p.file_rid,i.public_id,c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
            AND c.mtime_nanoseconds IS p.mtime_nanoseconds
        FROM ops_file_placement p JOIN identity i ON i.rid=p.file_rid
        LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
        WHERE p.present=1 AND p.pending=1 ORDER BY p.root,p.relative_path LIMIT ?1)", RowId(maxFilePlacementPage));
    std::vector<RowId> files;
    while (page.next()) {
        files.push_back(page.integer(0));
        if (page.integer(2)) playable.emplace_back(page.text(1));
    }
    for (const auto file : files) write(db, "UPDATE ops_file_placement SET pending=0 WHERE file_rid=?1", file);
    return !files.empty();
}

void verifyPlacementRoot(const Database &db, const UpdateFilePlacements &command)
{
    if (!command.enumeratedRoot) return;
    Query root(db, R"(SELECT r.absolute_path FROM ops_file_root r JOIN core_meta m ON m.singleton=1
        WHERE r.root=?1 AND r.epoch=?2 AND m.local_generation=?3)",
        command.scan.root, command.scan.epoch, command.scan.generation);
    if (!root.next())
        fail(CoreErrorCode::StaleRevision, "File scan is obsolete");
    const auto live = binding::FileContentProof::observeRoot(root.text(0));
    if (!live || *live != *command.enumeratedRoot)
        fail(CoreErrorCode::StaleRevision, "Source directory changed during enumeration");
}

PlacementUpdate updateFilePlacements(const Database &db, const UpdateFilePlacements &command,
    const std::function<bool()> &cancelled)
{
    Query root(db, R"(SELECT r.absolute_path FROM ops_file_root r JOIN core_meta m ON m.singleton=1
        WHERE r.root=?1 AND r.epoch=?2 AND m.local_generation=?3)",
        command.scan.root, command.scan.epoch, command.scan.generation);
    if (!root.next())
        fail(CoreErrorCode::StaleRevision, "File scan is obsolete");
    if (command.enumeratedRoot) {
        const auto live = binding::FileContentProof::observeRoot(root.text(0));
        if (!live || *live != *command.enumeratedRoot)
            fail(CoreErrorCode::StaleRevision, "Source directory changed during enumeration");
    }

    const std::string rootPath(root.text(0));
    PlacementUpdate result;
    result.handles.reserve(command.files.size());
    std::set<std::string_view> paths;
    std::optional<bool> adopted;
    MovedCarriedFiles moved(db);
    for (const auto &change : command.files) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "File placement command cancelled");
        checkChange(change);
        const auto &path = change.relativePath;
        if (!paths.emplace(path).second) fail(CoreErrorCode::Rejected, "Duplicate file placement in a batch");
        auto before = readFilePlacement(db, command.scan.root, path);
        if (before.has_value() != change.expectedVersion.has_value()
            || (before && before->handle.version != *change.expectedVersion))
            fail(CoreErrorCode::StaleRevision, "File placement version changed");

        if (!before && !adopted) adopted = adoptedLibrary(db);
        if (!before && *adopted && carryLegacyFileAt(db, rootPath, rootPath + (rootPath == "/" ? "" : "/") + path))
            before = readFilePlacement(db, command.scan.root, path);
        if (!before) {
            if (auto handle = *adopted ? moved.claim(command.scan.root, path, *change.signature) : std::nullopt) {
                result.changedLocalFiles.push_back(handle->file);
                result.handles.push_back(std::move(*handle));
                result.changed = true;
                continue;
            }
            result.handles.push_back(assignPlacement(db, command.scan.root, path, *change.signature));
            result.changed = true;
            continue;
        }

        const bool present = change.signature.has_value();
        const bool modified = present && before->signature != *change.signature;
        auto handle = before->handle;
        if (present != before->present || modified || change.reread) {
            handle.version = nextVersion(handle.version);
            const auto &signature = present ? *change.signature : before->signature;
            const bool returned = present && !before->present;
            const bool pending = before->pending || modified || change.reread || (present && before->failed)
                || (returned && retiredScannerBinding(db, handle.file));
            write(db, R"(UPDATE ops_file_placement SET version=?3,byte_size=?4,mtime_seconds=?5,
                mtime_nanoseconds=?6,present=?7,pending=?8 WHERE root=?1 AND relative_path=?2)",
                command.scan.root, path, handle.version, signature.size, signature.mtimeSeconds,
                signature.mtimeNanoseconds, RowId(present), RowId(pending));
            if (present != before->present || pending != before->pending) {
                result.changedLocalFiles.push_back(handle.file);
                recordBindingPlacement(db, command.scan, *before, handle, present);
            }
            if (present && before->failed)
                write(db, "DELETE FROM ops_file_failure WHERE file_rid=?1", *identityRow(db, handle.file));
            result.changed = true;
        }
        result.handles.push_back(std::move(handle));
    }
    return result;
}

}
