#include "domain/CatalogueChanges.h"

#include "domain/CoreGraph.h"
#include "domain/CoreSchema.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "musicdata/ReaderRules.h"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>

namespace muzaiten::domain {
namespace {

struct Entry {
    std::int64_t revision = 0;
    bool note = false;
    CatalogueChangeLog::Files files;
};

struct Log {
    std::mutex mutex;
    std::unordered_map<std::string, std::deque<Entry>> stores;
};

Log &log()
{
    static Log state;
    return state;
}

constexpr std::size_t maxEntries = 4096;

void trim(std::deque<Entry> &entries)
{
    while (entries.size() > maxEntries) entries.pop_front();
}

} // namespace

void CatalogueChangeLog::record(const std::string &store, std::int64_t revision, Files files)
{
    auto &state = log();
    std::scoped_lock lock(state.mutex);
    auto &entries = state.stores[store];
    // A higher revision already present belongs to a store that was replaced.
    std::erase_if(entries, [&](const Entry &entry) {
        return entry.revision > revision || (!entry.note && entry.revision == revision);
    });
    entries.push_back({revision, false, std::move(files)});
    trim(entries);
}

void CatalogueChangeLog::discard(const std::string &store, std::int64_t revision)
{
    auto &state = log();
    std::scoped_lock lock(state.mutex);
    if (const auto found = state.stores.find(store); found != state.stores.end())
        std::erase_if(found->second, [&](const Entry &entry) { return !entry.note && entry.revision == revision; });
}

void CatalogueChangeLog::note(const std::string &store, std::int64_t revision, Files files)
{
    if (files && files->empty()) return;
    auto &state = log();
    std::scoped_lock lock(state.mutex);
    auto &entries = state.stores[store];
    if (!entries.empty() && entries.back().note && entries.back().revision == revision
        && entries.back().files && files && entries.back().files->size() + files->size() <= maxFiles) {
        auto &held = *entries.back().files;
        for (auto &file : *files)
            if (std::ranges::find(held, file) == held.end()) held.push_back(std::move(file));
        return;
    }
    entries.push_back({revision, true, std::move(files)});
    trim(entries);
}

CatalogueChangeLog::Files CatalogueChangeLog::between(const std::string &store, std::int64_t from, std::int64_t to)
{
    if (to < from) return std::nullopt;
    auto &state = log();
    std::scoped_lock lock(state.mutex);
    const auto found = state.stores.find(store);
    std::set<std::string> files;
    std::int64_t steps = 0;
    if (found != state.stores.end()) {
        for (const auto &entry : found->second) {
            const bool step = !entry.note && entry.revision > from && entry.revision <= to;
            if (!step && !(entry.note && entry.revision >= from)) continue;
            if (!entry.files) return std::nullopt;
            files.insert(entry.files->begin(), entry.files->end());
            if (files.size() > maxFiles) return std::nullopt;
            steps += step ? 1 : 0;
        }
    }
    if (steps != to - from) return std::nullopt;
    return std::vector<std::string>(files.begin(), files.end());
}

namespace detail {
namespace {

using namespace musicdata;

class ChangedFiles {
public:
    ChangedFiles(const Database &database, const std::function<bool()> &stop)
        : db(database), cancelled(stop) {}

    void entity(std::string_view id)
    {
        const auto kind = prefix(id);
        if (kind == "file") files.emplace(id);
        else if (kind == "recording" || kind == "track") {
            if (const auto rid = identityRow(db, id)) target(*rid, kind == "recording");
        } else if (kind == "release") {
            release(id);
        } else if (kind == "annotation") {
            Query subject(db, R"(SELECT s.public_id FROM identity i JOIN annotation a ON a.rid=i.rid
                JOIN annotation_key k ON k.k=a.k JOIN identity s ON s.rid=k.subject_rid WHERE i.public_id=?1)", id);
            if (subject.next()) entity(std::string(subject.text(0)));
        }
    }

    // Files on any track of the release, and files whose scan observed it.
    void release(std::string_view id)
    {
        const auto rid = identityRow(db, id);
        if (!rid) return;
        Query tracks(db, "SELECT track_rid FROM track_owner WHERE release_rid=?1", *rid);
        while (tracks.next()) target(tracks.integer(0), false);
        Query evidence(db, "SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid WHERE e.subject_rid=?1", *rid);
        while (evidence.next()) {
            check();
            const auto body = decodeRecord(evidence.bytes(0), CatalogueBatch::maxRecordBytes);
            const auto *source = member(body, "source");
            if (!source) continue;
            if (const auto file = textMember(*source, "file"); !file.empty()) files.emplace(file);
        }
    }

    bool full() const { return files.size() > CatalogueChangeLog::maxFiles; }

    std::set<std::string, std::less<>> files;

private:
    void check() const
    {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Catalogue change listing cancelled");
    }

    // A link row outlives its assertions, so the rows also name the files that
    // a withdrawn link used to bind.
    void target(RowId rid, bool recording)
    {
        std::vector<RowId> members{rid};
        Query group(db, R"(SELECT member_rid FROM alias WHERE relation='same-as' AND canon_rid=(
            SELECT canon_rid FROM alias WHERE relation='same-as' AND member_rid=?1))", rid);
        while (group.next()) if (group.integer(0) != rid) members.push_back(group.integer(0));
        for (const auto member : members) {
            if (full() || !targets.insert(member).second) continue;
            check();
            Query bound(db, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.from_rid
                WHERE k.to_rid=?1 AND k.relation='file-of')", member);
            while (bound.next() && !full()) files.emplace(bound.text(0));
            if (!recording) continue;
            Query captured(db, R"(SELECT i.public_id FROM identity r JOIN ops_file_capture c ON c.recording=r.public_id
                JOIN identity i ON i.rid=c.file_rid WHERE r.rid=?1)", member);
            while (captured.next() && !full()) files.emplace(captured.text(0));
            Query plays(db, "SELECT from_rid FROM link_key WHERE to_rid=?1 AND relation='plays-recording'", member);
            while (plays.next() && !full()) target(plays.integer(0), false);
        }
    }

    const Database &db;
    const std::function<bool()> &cancelled;
    std::set<RowId> targets;
};

} // namespace

std::string catalogueChangeStore(const Database &db)
{
    const auto *path = sqlite3_db_filename(db.get(), "main");
    Query row(db, "SELECT local_generation FROM core_meta WHERE singleton=1");
    if (!path || !*path || !row.next()) return {};
    return std::string(path) + '|' + std::string(row.text(0));
}

CatalogueChangeLog::Files changedCatalogueFiles(const Database &db, const CatalogueCommit &commit,
    const std::function<bool()> &cancelled)
{
    const auto &scope = commit.invalidation;
    if (!commit.changedReleases || commit.changedFileRoot || scope.trust
        || pragma(db, "PRAGMA user_version") < captureSchemaVersion) return std::nullopt;
    ChangedFiles changed(db, cancelled);
    changed.files.insert(commit.changedLocalFiles.begin(), commit.changedLocalFiles.end());
    for (const auto &link : scope.links) {
        changed.entity(link.from);
        if (const auto *to = std::get_if<EntityTarget>(&link.to)) changed.entity(to->id);
        if (changed.full()) return std::nullopt;
    }
    for (const auto &annotation : scope.annotations) {
        changed.entity(annotation.subject);
        if (changed.full()) return std::nullopt;
    }
    for (const auto &alias : scope.aliases) {
        const auto kind = prefix(alias.id);
        // An artist alias can regroup every album that credits the artist.
        if (kind == "artist") return std::nullopt;
        changed.entity(alias.id);
        if (changed.full()) return std::nullopt;
    }
    for (const auto &release : *commit.changedReleases) {
        changed.release(release);
        if (changed.full()) return std::nullopt;
    }
    return std::vector<std::string>(changed.files.begin(), changed.files.end());
}

} // namespace detail
} // namespace muzaiten::domain
