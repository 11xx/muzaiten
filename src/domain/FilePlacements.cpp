#include "domain/FilePlacementsSql.h"

#include "domain/CoreGraph.h"
#include "musicdata/TypeId.h"

#include <limits>
#include <set>

namespace muzaiten::domain::detail {
namespace {

RowId nextVersion(RowId value)
{
    if (value == std::numeric_limits<RowId>::max())
        fail(CoreErrorCode::ResourceRefused, "File placement version exhausted");
    return value + 1;
}

FilePlacement placement(const Query &row)
{
    ScanFileSignature signature{row.integer(3), row.integer(4), std::nullopt};
    if (!row.null(5)) signature.mtimeNanoseconds = static_cast<int>(row.integer(5));
    return {std::string(row.text(0)), {std::string(row.text(1)), row.integer(2)}, signature,
        row.integer(6) != 0, row.integer(7) != 0};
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

void checkChange(const ScanFileChange &change)
{
    checkScanPath(change.relativePath, false);
    if (change.expectedVersion && *change.expectedVersion <= 0)
        fail(CoreErrorCode::Rejected, "Invalid file placement version");
    if (!change.signature) {
        if (!change.expectedVersion) fail(CoreErrorCode::Rejected, "Missing file has no expected placement");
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
    if (auto existing = findFileRoot(db, command.absoluteRoot)) {
        existing->epoch = nextVersion(existing->epoch);
        write(db, "UPDATE ops_file_root SET epoch=?2 WHERE root=?1", existing->root, existing->epoch);
        return *existing;
    }
    write(db, "INSERT INTO ops_file_root(absolute_path,epoch) VALUES(?1,1)", command.absoluteRoot);
    return {db.inserted(), 1, readInstallation(db).localGeneration};
}

std::optional<FilePlacement> readFilePlacement(const Database &db, RowId root, std::string_view relativePath)
{
    Query row(db, R"(SELECT p.relative_path,i.public_id,p.version,p.byte_size,p.mtime_seconds,
        p.mtime_nanoseconds,p.present,p.pending FROM ops_file_placement p
        JOIN identity i ON i.rid=p.file_rid WHERE p.root=?1 AND p.relative_path=?2)", root, relativePath);
    if (!row.next()) return {};
    return placement(row);
}

std::vector<FilePlacement> readFilePlacements(const Database &db, RowId root, std::string_view after,
    unsigned limit, FilePlacementFilter filter)
{
    const auto sql = filter == FilePlacementFilter::Pending
        ? R"(SELECT p.relative_path,i.public_id,p.version,p.byte_size,p.mtime_seconds,
            p.mtime_nanoseconds,p.present,p.pending FROM ops_file_placement p
            JOIN identity i ON i.rid=p.file_rid WHERE p.root=?1 AND p.relative_path>?2
            AND p.present=1 AND p.pending=1 ORDER BY p.relative_path LIMIT ?3)"
        : R"(SELECT p.relative_path,i.public_id,p.version,p.byte_size,p.mtime_seconds,
            p.mtime_nanoseconds,p.present,p.pending FROM ops_file_placement p
            JOIN identity i ON i.rid=p.file_rid WHERE p.root=?1 AND p.relative_path>?2
            ORDER BY p.relative_path LIMIT ?3)";
    Query rows(db, sql, root, after, limit);
    std::vector<FilePlacement> result;
    while (rows.next()) result.push_back(placement(rows));
    return result;
}

PlacementUpdate updateFilePlacements(const Database &db, const UpdateFilePlacements &command,
    const std::function<bool()> &cancelled)
{
    Query root(db, R"(SELECT 1 FROM ops_file_root r JOIN core_meta m ON m.singleton=1
        WHERE r.root=?1 AND r.epoch=?2 AND m.local_generation=?3)",
        command.scan.root, command.scan.epoch, command.scan.generation);
    if (!root.next())
        fail(CoreErrorCode::StaleRevision, "File scan is obsolete");

    PlacementUpdate result;
    result.handles.reserve(command.files.size());
    std::set<std::string_view> paths;
    for (const auto &change : command.files) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "File placement command cancelled");
        checkChange(change);
        const auto &path = change.relativePath;
        if (!paths.emplace(path).second) fail(CoreErrorCode::Rejected, "Duplicate file placement in a batch");
        const auto before = readFilePlacement(db, command.scan.root, path);
        if (before.has_value() != change.expectedVersion.has_value()
            || (before && before->handle.version != *change.expectedVersion))
            fail(CoreErrorCode::StaleRevision, "File placement version changed");

        if (!before) {
            result.handles.push_back(assignPlacement(db, command.scan.root, path, *change.signature));
            result.changed = true;
            continue;
        }

        const bool present = change.signature.has_value();
        const bool modified = present && before->signature != *change.signature;
        auto handle = before->handle;
        if (present != before->present || modified) {
            handle.version = nextVersion(handle.version);
            const auto &signature = present ? *change.signature : before->signature;
            write(db, R"(UPDATE ops_file_placement SET version=?3,byte_size=?4,mtime_seconds=?5,
                mtime_nanoseconds=?6,present=?7,pending=?8 WHERE root=?1 AND relative_path=?2)",
                command.scan.root, path, handle.version, signature.size, signature.mtimeSeconds,
                signature.mtimeNanoseconds, RowId(present), RowId(before->pending || modified));
            result.changed = true;
        }
        result.handles.push_back(std::move(handle));
    }
    return result;
}

}
