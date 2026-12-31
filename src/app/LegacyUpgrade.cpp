#include "app/LegacyUpgrade.h"

#include "app/LegacyConversion.h"
#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/Version.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/HistoryRecords.h"
#include "domain/HistoryStore.h"
#include "domain/PairProtocol.h"
#include "musicdata/TransformRecords.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <format>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

namespace LegacyUpgrade {
namespace {

using namespace muzaiten::domain;
using namespace muzaiten::domain::detail;
using LegacySource::Store;
using muzaiten::native::Json;
namespace fs = std::filesystem;
namespace nj = muzaiten::native;

constexpr auto stateSchema = "muzaiten-legacy-upgrade-state/1";
constexpr auto operationPrefix = "upgrade-";
constexpr auto preparationReceipt = "legacy-preparation.json";
constexpr auto lineageRegistry = ".legacy-lineage.sqlite";
constexpr int maxUnfinishedAttempts = 3;
constexpr std::size_t maxReceiptBytes = 1024 * 1024;

// Ends a run with a known outcome.
struct Ended {
    Status status;
    std::string reason, detail;
};

[[noreturn]] void refuse(std::string reason, std::string detail)
{
    throw Ended{Status::Refused, std::move(reason), std::move(detail)};
}

[[noreturn]] void failed(std::string reason, std::string detail)
{
    throw Ended{Status::Failed, std::move(reason), std::move(detail)};
}

class Fd {
public:
    explicit Fd(int value = -1) : fd(value) {}
    ~Fd() { if (fd >= 0) ::close(fd); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    const int fd;
};

bool present(const fs::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0) return true;
    if (errno == ENOENT || errno == ENOTDIR) return false;
    failed("storage", "Cannot inspect " + path.string());
}

// Directories that a look at the originals may leave behind, empty.
struct ScratchTraces {
    const fs::path scratch, created;
    ~ScratchTraces()
    {
        (void)::rmdir(scratch.c_str());
        if (!created.empty()) (void)::rmdir(created.c_str());
    }
};

void syncDirectory(const fs::path &path)
{
    const Fd directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (directory.fd < 0 || ::fsync(directory.fd) != 0) failed("storage", "Cannot sync " + path.string());
}

struct Places {
    explicit Places(const AppPaths::Profile &profile)
        : area(StorePaths::upgradeArea(profile.data)), workspace(area / "workspace"), state(area / "state.json"),
          generations(fs::path(profile.data) / "generations"), selected(generations / "selected.cbor"),
          adoption(generations / legacyAdoptionName), rollback(generations / legacyRollbackName) {}

    fs::path preparation(const std::string &operation) const { return workspace / ("prepared-" + operation); }

    const fs::path area, workspace, state, generations, selected, adoption, rollback;
};

void privateDirectory(const fs::path &path)
{
    struct stat info{};
    if ((::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) || ::lstat(path.c_str(), &info) != 0)
        failed("storage", "Cannot create the upgrade directory " + path.string());
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 077))
        refuse("unsafe-profile", "The upgrade directory must be private and owned by you: " + path.string());
}

// An unreadable file reads as an empty object.
Json readObject(const fs::path &file)
{
    const auto raw = nj::readFileText(file.string(), maxReceiptBytes);
    if (!raw) return Json::object();
    auto body = nj::parseJsonObject(*raw);
    return body ? std::move(*body) : Json::object();
}

// What earlier runs left for this one. Losing it costs a repeated attempt.
struct Memory {
    bool keptByChoice = false;
    std::string failureVersion, failureReason, failureDetail;
    std::string attemptVersion;
    int attempts = 0;

    static Memory read(const fs::path &file)
    {
        Memory memory;
        const auto body = readObject(file);
        if (nj::getString(body, "schema") != stateSchema) return memory;
        memory.keptByChoice = nj::getBool(body, "kept_by_choice", false);
        const auto failure = nj::getObjectOrEmpty(body, "failure");
        memory.failureVersion = nj::getString(failure, "version");
        memory.failureReason = nj::getString(failure, "reason");
        memory.failureDetail = nj::getString(failure, "detail");
        const auto attempt = nj::getObjectOrEmpty(body, "attempt");
        memory.attemptVersion = nj::getString(attempt, "version");
        memory.attempts = nj::getInt(attempt, "count", 0);
        return memory;
    }

    bool store(const fs::path &file) const
    {
        Json body{{"schema", stateSchema}};
        if (keptByChoice) body["kept_by_choice"] = true;
        if (!failureVersion.empty())
            body["failure"] = Json{{"version", failureVersion}, {"reason", failureReason}, {"detail", failureDetail},
                {"at", std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count()}};
        if (attempts) body["attempt"] = Json{{"version", attemptVersion}, {"count", attempts}};
        const auto staged = file.string() + ".tmp";
        const auto text = nj::dumpJson(body);
        {
            const Fd out(::open(staged.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (out.fd < 0) return false;
            for (std::size_t done = 0; done < text.size();) {
                const auto count = ::write(out.fd, text.data() + done, text.size() - done);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) return false;
                done += static_cast<std::size_t>(count);
            }
            if (::fsync(out.fd) != 0) return false;
        }
        if (::rename(staged.c_str(), file.c_str()) != 0) return false;
        const Fd directory(::open(file.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        return directory.fd >= 0 && ::fsync(directory.fd) == 0;
    }
};

std::uint64_t availableSpace(const fs::path &directory)
{
    struct statvfs info{};
    if (::statvfs(directory.c_str(), &info) != 0) failed("storage", "Cannot read the free space of " + directory.string());
    return static_cast<std::uint64_t>(info.f_bavail) * static_cast<std::uint64_t>(info.f_frsize);
}

// The copy of the originals, the staged records, the assignments and the pair
// exist at the same time. Their size follows the number of rows, with the
// length of texts showing in the size of the originals.
std::uint64_t spaceNeeded(const std::vector<LegacySource::StoreSurvey> &stores)
{
    std::uint64_t needed = 64ULL << 20;
    for (const auto &store : stores) {
        const auto bytes = static_cast<std::uint64_t>(store.bytes);
        const bool older = store.present && store.version < LegacySource::newestVersion(store.store);
        needed += 2 * bytes + (older ? bytes : 0) + 6 * 1024 * static_cast<std::uint64_t>(store.rows);
    }
    return needed;
}

std::string sizeText(std::uint64_t bytes)
{
    const auto megabytes = (bytes + (1ULL << 20) - 1) >> 20;
    return megabytes < 10 * 1024 ? std::format("{} MB", megabytes) : std::format("{:.1f} GB", static_cast<double>(megabytes) / 1024);
}

bool folderPresent(const std::string &folder)
{
    std::error_code error;
    // An unmounted drive leaves its mount point behind, empty.
    return fs::directory_iterator(folder, error) != fs::directory_iterator() && !error;
}

AppPaths::Profile profileAt(const fs::path &root)
{
    const auto path = root.string();
    return {path, path + "/data", path + "/state", path + "/cache", path + "/config"};
}

std::int64_t count(const muzaiten::domain::detail::Database &db, std::string_view sql)
{
    Query query(db, sql);
    return query.next() ? query.integer(0) : 0;
}

bool holdsTrue(muzaiten::musicdata::ByteView body)
{
    using namespace muzaiten::musicdata;
    const auto record = decodeRecord(body);
    const auto *value = get<bool>(member(record, "value"));
    return value && *value;
}

// Places of the current and the saved queues, read as the player restores them.
std::int64_t queuePlaces(const muzaiten::domain::detail::Database &state)
{
    const auto setting = [&](std::string_view key) {
        Query row(state, "SELECT value FROM settings WHERE key=?1", key);
        return row.next() ? nj::parseJsonObject(row.text(0)).value_or(Json::object()) : Json::object();
    };
    std::int64_t places = 0;
    const auto add = [&](const Json &queue) {
        for (const auto &track : nj::getArrayOrEmpty(queue, "tracks"))
            if (!nj::getString(track, "path").empty()) ++places;
    };
    add(setting("queue.state"));
    const auto snapshots = setting("queue.snapshots");
    for (const auto &queue : nj::getArrayOrEmpty(snapshots, "saved")) add(queue);
    std::unordered_set<std::string> seenRadio, seen;
    const auto addOnce = [&](const Json &queue, bool radio) {
        if (!queue.is_object() || queue.empty()) return;
        radio = radio || nj::trimUnicode(nj::getString(queue, "source")) == "radio";
        const auto id = nj::getString(queue, "id");
        if (id.empty() || (radio ? seenRadio : seen).insert(id).second) add(queue);
    };
    for (const auto &queue : nj::getArrayOrEmpty(snapshots, "radioBacklog")) addOnce(queue, true);
    addOnce(nj::getObjectOrEmpty(snapshots, "previous"), false);
    for (const auto &queue : nj::getArrayOrEmpty(snapshots, "backlog")) addOnce(queue, false);
    return places;
}

std::vector<Count> comparePair(const LegacySource::Capture &source, const LegacyPreparation &command,
    const HistoryPath &pair, const std::string &listener, const std::function<bool()> &stopped)
{
    using Reader = muzaiten::domain::detail::Database;
    const Reader library(source.path(Store::Library), false), playlists(source.path(Store::Playlists), false),
        history(source.path(Store::History), false), state(source.path(Store::State), false),
        lineage(command.workspace / lineageRegistry, false);
    const auto coreStore = checkedResult(CoreStore::open(pair.corePath()));
    const auto historyStore = checkedResult(HistoryStore::open(pair));
    const auto &core = PairProtocol::sql(coreStore);
    const auto &listens = PairProtocol::sql(historyStore);

    Count files{"files"}, ratings{"ratings"};
    Query paths(library, "SELECT path FROM tracks");
    while (paths.next())
        if (LegacySource::subjectCoordinate(paths.text(0)).starts_with('/')) ++files.original;
    files.converted = count(core, "SELECT count(*) FROM record WHERE kind='file'");

    // Every explicit rating must stand as a current rating of its song.
    Query rated(library, "SELECT track_path,rating_0_100 FROM user_track_ratings WHERE rating_0_100 IS NOT NULL");
    while (rated.next()) {
        checkCancelled(stopped);
        ++ratings.original;
        Query assigned(lineage, "SELECT id FROM assigned WHERE kind='recording' AND coordinate=?1",
            LegacySource::subjectCoordinate(rated.text(0)));
        if (!assigned.next()) continue;
        Query heads(core, R"(SELECT r.body FROM annotation_key k JOIN annotation_head h USING(k)
            JOIN annotation a ON a.rid=h.rid JOIN record r ON r.rid=h.rid
            WHERE k.listener_rid=(SELECT rid FROM identity WHERE public_id=?1)
              AND k.subject_rid=(SELECT rid FROM identity WHERE public_id=?2)
              AND k.kind='rating/1' AND a.state='set')", listener, assigned.text(0));
        while (heads.next()) {
            const auto record = muzaiten::musicdata::decodeRecord(heads.bytes(0));
            const auto *score = muzaiten::musicdata::get<std::uint64_t>(muzaiten::musicdata::member(record, "value"));
            if (!score || static_cast<std::int64_t>(*score) != rated.integer(1)) continue;
            ++ratings.converted;
            break;
        }
    }

    Count neverRadio{"never_radio", count(library, "SELECT count(*) FROM user_track_flags WHERE never_radio<>0")};
    Count noLearn{"no_learn", count(library, "SELECT count(*) FROM user_track_flags WHERE no_learn<>0")};
    Query flags(core, R"(SELECT k.kind,r.body FROM annotation_key k JOIN annotation_head h USING(k)
        JOIN record r ON r.rid=h.rid WHERE k.kind IN ('org.muzaiten.never-radio/1','org.muzaiten.no-learn/1'))");
    while (flags.next())
        if (holdsTrue(flags.bytes(1))) ++(flags.text(0) == "org.muzaiten.no-learn/1" ? noLearn : neverRadio).converted;

    const auto occurrences = [&](std::string_view kind) {
        Query query(core, R"(SELECT count(*) FROM occurrence o JOIN playlist p USING(playlist_rid)
            WHERE o.current=1 AND p.retired=0 AND p.kind=?1)", kind);
        return query.next() ? query.integer(0) : 0;
    };
    return {files, ratings, neverRadio, noLearn,
        {"playlists", count(playlists, "SELECT count(*) FROM playlists"),
            count(core, "SELECT count(*) FROM playlist WHERE kind='playlist' AND retired=0")},
        {"playlist_places", count(playlists, "SELECT count(*) FROM playlist_items"), occurrences("playlist")},
        {"queue_places", queuePlaces(state), occurrences("queue")},
        {"listens", count(history, "SELECT (SELECT count(*) FROM listens)+(SELECT count(*) FROM imported_listens)"),
            count(listens, "SELECT count(*) FROM history_listen")}};
}

// Counts the values to carry and those that arrived unchanged.
Count compareValues(std::string_view name, const muzaiten::domain::detail::Database &original,
    const muzaiten::domain::detail::Database &runtime, const std::string &table, const std::string &key,
    const std::string &value, const std::function<bool(std::string_view)> &carried)
{
    Count result{name};
    Query rows(original, "SELECT " + key + ',' + value + " FROM " + table + " ORDER BY " + key);
    while (rows.next()) {
        if (!carried(rows.text(0))) continue;
        ++result.original;
        Query held(runtime, "SELECT " + value + " FROM " + table + " WHERE " + key + "=?1", rows.text(0));
        if (held.next() && held.text(0) == rows.text(1)) ++result.converted;
        else if (result.missing.empty()) result.missing = rows.text(0);
    }
    return result;
}

std::vector<Count> compareRuntime(const LegacySource::Capture &source, const AppPaths::Profile &runtime)
{
    using Reader = muzaiten::domain::detail::Database;
    const Reader library(source.path(Store::Library), false), history(source.path(Store::History), false),
        state(source.path(Store::State), false);
    // Private stores of the pair. A writable connection removes its WAL again.
    const Reader settings(fs::path(runtime.state) / "state.sqlite", true);
    const Reader player(fs::path(runtime.data) / "library.sqlite", true);
    const Reader deliveries(fs::path(runtime.state) / "scrobble-delivery.sqlite", true);
    auto waiting = count(history, R"(SELECT count(*) FROM listen_deliveries d JOIN listens l ON l.id=d.listen_id
        WHERE d.sent=0)");
    if (!count(history, "SELECT count(*) FROM meta WHERE key='deliveriesMigratedFromLegacyFlags'"))
        waiting += count(history, R"(SELECT
            (SELECT count(*) FROM listens l WHERE l.owed_lastfm AND NOT l.sent_lastfm AND NOT EXISTS(
                SELECT 1 FROM listen_deliveries d WHERE d.listen_id=l.id AND d.destination_id='lastfm'))
            +(SELECT count(*) FROM listens l WHERE l.owed_listenbrainz AND NOT l.sent_listenbrainz AND NOT EXISTS(
                SELECT 1 FROM listen_deliveries d WHERE d.listen_id=l.id AND d.destination_id='listenbrainz')))");
    return {
        compareValues("settings", state, settings, "settings", "key", "value",
            [](std::string_view key) { return key != "queue.state" && key != "queue.snapshots"; }),
        compareValues("library_settings", library, player, "app_settings", "key", "value",
            LegacySource::carriesLibrarySetting),
        compareValues("radio_weight_profiles", library, player, "radio_weight_profiles", "name", "weights_json",
            [](std::string_view) { return true; }),
        {"waiting_deliveries", waiting, count(deliveries,
            "SELECT count(*) FROM scrobble_delivery WHERE generation_id='legacy-installation' AND ready=1 AND sent=0")}};
}

void requireEqual(const std::vector<Count> &counts)
{
    const auto *difference = firstDifference(counts);
    if (!difference) return;
    std::string name(difference->name);
    std::ranges::replace(name, '_', ' ');
    const auto missing = difference->missing.empty() ? std::string() : std::format(" ({} would be lost)", difference->missing);
    failed("counts-differ", std::format("The new library would hold {} {} instead of {}{}. The old library stays in use.",
        difference->converted, name, difference->original, missing));
}

class Run {
public:
    explicit Run(const Options &request) : options(request), places(request.profile) {}

    Outcome execute()
    {
        try {
            if (options.checkOnly) check();
            else upgrade();
        } catch (const Ended &end) {
            end_(end);
        }
        return std::move(outcome);
    }

private:
    const Options &options;
    const Places places;
    Outcome outcome;
    Memory memory;

    void end_(const Ended &end)
    {
        outcome.status = end.status;
        outcome.reason = end.reason;
        outcome.detail = end.detail;
    }

    void report(Phase phase, std::uint64_t done = 0, std::uint64_t total = 0) const
    {
        if (options.progress) options.progress(phase, done, total);
    }

    bool stopRequested() const { return options.stopped && options.stopped(); }

    // Turns whatever a step throws into the way this run ends.
    template<class Call>
    void guarded(Call call)
    {
        try {
            call();
        } catch (const Ended &) {
            throw;
        } catch (const StartupStorage::Failure &failure) {
            if (stopRequested()) stopped();
            const auto &issue = failure.report.issues.front();
            const auto detail = issue.path.empty() ? issue.error : issue.error + " (" + issue.path + ")";
            if (issue.store == "profile" || issue.error == LegacySource::storeInUse)
                refuse("busy", detail);
            storageFailure(issue.store + "-database", detail);
        } catch (const StorePaths::Refusal &refusal) {
            refuse("unsafe-profile", std::string(refusal.what()) + " (" + refusal.path + ")");
        } catch (const Failure &failure) {
            coreFailure(failure.error);
        } catch (const std::bad_alloc &) {
            failed("memory", "There is not enough memory for the upgrade.");
        } catch (const std::exception &error) {
            storageFailure("unexpected", error.what());
        }
    }

    [[noreturn]] void coreFailure(const CoreError &error) const
    {
        if (error.code == CoreErrorCode::Cancelled || stopRequested()) stopped();
        if (error.code == CoreErrorCode::Busy) refuse("busy", error.detail);
        if (error.code == CoreErrorCode::Rejected) failed("unreadable-content", error.detail);
        storageFailure("storage", error.detail);
    }

    [[noreturn]] void storageFailure(std::string reason, std::string detail) const
    {
        std::error_code ignored;
        const auto space = fs::space(options.profile.data, ignored);
        if (!ignored && space.available < (16ULL << 20))
            failed("disk-full", "The disk filled up during the upgrade. " + detail);
        failed(std::move(reason), std::move(detail));
    }

    [[noreturn]] static void stopped()
    {
        throw Ended{Status::Stopped, "stopped", "The upgrade was stopped. The old library stays in use."};
    }

    StoreGeneration originals() const { return StoreGeneration::originals(options.profile); }

    enum class Standing { Original, Selected, Interrupted, RolledBack };
    Standing standing() const
    {
        if (present(places.selected)) return Standing::Selected;
        if (present(places.rollback)) return Standing::RolledBack;
        return present(places.adoption) ? Standing::Interrupted : Standing::Original;
    }

    std::string storedOperation() const
    {
        const auto receipt = adoptionReceipt();
        return nj::getString(nj::getObjectOrEmpty(receipt, "input"), "operation");
    }

    Json adoptionReceipt() const
    {
        auto receipt = readObject(places.adoption);
        if (receipt.empty())
            refuse("unsafe-profile", "The adoption receipt cannot be read (" + places.adoption.string() + ")");
        return receipt;
    }

    // Ends the run where the profile is settled or waits for its owner.
    // Returns true when this run has a begun switch to finish.
    bool admitStanding()
    {
        switch (standing()) {
        case Standing::Selected:
            throw Ended{Status::AlreadyOnCore, {}, "This library is already on the new storage."};
        case Standing::RolledBack:
            if (!options.requested) staysOld();
            refuse("rolled-back", "This library went back to the old storage with legacy-bridge rollback. "
                "Select the retained library again with legacy-bridge resume.");
        case Standing::Interrupted:
            if (!storedOperation().starts_with(operationPrefix))
                refuse("reviewed-adoption", "A reviewed adoption is unfinished. Repeat its legacy-bridge confirm command.");
            return true;
        case Standing::Original:
            break;
        }
        if (keepsOldStorage() && !options.requested) staysOld();
        return false;
    }

    // Whether the listener wants the old storage. Every record of such a choice
    // is asked here. A rollback of a retained pair has its own standing.
    bool keepsOldStorage() const { return memory.keptByChoice; }

    [[noreturn]] static void staysOld()
    {
        throw Ended{Status::StaysOnOldStorage, {}, "This library stays on the old storage by choice."};
    }

    void admitEarlierFailure() const
    {
        if (options.requested || memory.failureVersion != muzaiten::buildVersion) return;
        failed(memory.failureReason, memory.failureDetail);
    }

    // Reads the originals in place and refuses what cannot be converted.
    std::vector<LegacySource::StoreSurvey> survey()
    {
        auto source = originals();
        LegacySource::CaptureOptions reading;
        reading.scratchParent = options.profile.cache;
        reading.stopped = options.stopped;
        reading.instanceOwned = options.instanceOwned;
        std::vector<LegacySource::StoreSurvey> stores;
        const fs::path cache(options.profile.cache);
        const ScratchTraces traces{cache / "legacy-survey", present(cache) ? fs::path() : cache};
        try {
            guarded([&] { stores = LegacySource::survey(source, reading); });
        } catch (Ended &end) {
            // Nothing was attempted, so nothing is held against this version.
            if (end.status == Status::Failed) end.status = Status::Refused;
            throw;
        }
        for (const auto &store : stores)
            outcome.stores.push_back({std::string(LegacySource::storeName(store.store)), store.present, store.version,
                LegacySource::newestVersion(store.store), store.bytes});
        if (std::ranges::none_of(stores, &LegacySource::StoreSurvey::present))
            throw Ended{Status::NothingToUpgrade, {}, "There is no old library in this profile."};
        guarded([&] { source.checkAdoptionProfile(); });
        for (const auto &store : stores) {
            const auto name = std::string(LegacySource::storeName(store.store));
            if (store.store == Store::Library && !store.present)
                refuse("library-missing", "The music library database is missing while other databases are present (" + store.path + ")");
            const auto newest = LegacySource::newestVersion(store.store);
            if (store.version > newest)
                refuse("newer-schema", std::format("The {} database has schema {}, written by a newer Muzaiten. "
                    "This version reads schemas up to {}.", name, store.version, newest));
            for (const auto &folder : store.folders)
                if (!folderPresent(folder)) outcome.absentFolders.push_back(folder);
        }
        outcome.spaceNeeded = spaceNeeded(stores);
        return stores;
    }

    void admitSpace()
    {
        guarded([&] { outcome.spaceAvailable = availableSpace(options.profile.data); });
        if (outcome.spaceAvailable < outcome.spaceNeeded)
            refuse("space", std::format("The upgrade needs {} of free space in {} and finds {}.",
                sizeText(outcome.spaceNeeded), options.profile.data, sizeText(outcome.spaceAvailable)));
    }

    void check()
    {
        report(Phase::Check);
        memory = Memory::read(places.state);
        const bool unfinished = admitStanding();
        if (!unfinished) admitEarlierFailure();
        survey();
        admitSpace();
        outcome.status = Status::Ready;
        outcome.detail = unfinished ? "A begun upgrade would be finished." : "The upgrade can start.";
    }

    void upgrade()
    {
        report(Phase::Check);
        if (standing() == Standing::Selected) {
            clean();
            throw Ended{Status::AlreadyOnCore, {}, "This library is already on the new storage."};
        }
        memory = Memory::read(places.state);
        bool unfinished = admitStanding();
        std::vector<LegacySource::StoreSurvey> stores;
        if (!unfinished) {
            admitEarlierFailure();
            stores = survey();
            admitSpace();
        }
        privateDirectory(places.area);
        const Fd area(::open(places.area.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (area.fd < 0 || ::flock(area.fd, LOCK_EX | LOCK_NB) != 0)
            refuse("busy", "Another upgrade of this library is running.");
        // Another run may have ended between the first look and the lock.
        memory = Memory::read(places.state);
        unfinished = admitStanding();
        if (!unfinished) admitEarlierFailure();

        const bool sameVersion = memory.attemptVersion == muzaiten::buildVersion;
        const bool tooMany = !options.requested && sameVersion && memory.attempts >= maxUnfinishedAttempts;
        memory.attempts = sameVersion && !tooMany && !options.requested ? memory.attempts + 1 : 1;
        memory.attemptVersion = muzaiten::buildVersion;
        try {
            if (tooMany) {
                if (unfinished) undoSwitch();
                failed("interrupted", std::format("The upgrade ended unexpectedly {} times.", maxUnfinishedAttempts));
            }
            if (!memory.store(places.state)) storageFailure("storage", "Cannot write " + places.state.string());
            if (unfinished) finish();
            else convert(stores);
        } catch (const Ended &end) {
            close(end);
            throw;
        }
        outcome.status = Status::Upgraded;
        outcome.detail = "This library is now on the new storage. The old databases are unchanged.";
        // The library is selected. Working files that resist are removed at a later start.
        std::error_code ignored;
        fs::remove(places.state, ignored);
        cleanWorkspace();
    }

    // Records how a run ended that did not select the pair.
    void close(const Ended &end)
    {
        std::error_code ignored;
        // A begun switch keeps every library closed. Only a busy profile leaves
        // it for the next run.
        if (end.status != Status::Refused) {
            try {
                undoSwitch();
            } catch (const Ended &) {
            }
        }
        if (standing() != Standing::Interrupted) fs::remove_all(places.workspace, ignored);
        memory.attempts = 0;
        if (end.status == Status::Failed) {
            memory.failureVersion = muzaiten::buildVersion;
            memory.failureReason = end.reason;
            memory.failureDetail = end.detail;
        }
        (void)memory.store(places.state);
    }

    LegacySource::CaptureOptions captureOptions(std::uint64_t bytes, bool older = false) const
    {
        LegacySource::CaptureOptions capture;
        capture.scratchParent = places.workspace.string();
        capture.stopped = options.stopped;
        capture.retainOwners = true;
        capture.scratchInProfile = true;
        capture.migrateCopies = true;
        capture.createMissing = true;
        capture.instanceOwned = options.instanceOwned;
        capture.advanced = counter(Phase::Copy, bytes, older ? std::optional(Phase::Migrate) : std::nullopt);
        return capture;
    }

    std::function<void(std::uint64_t)> counter(Phase phase, std::uint64_t total,
        std::optional<Phase> next = std::nullopt) const
    {
        if (!options.progress) return {};
        report(phase, 0, total);
        return [this, phase, total, next, done = std::uint64_t(0), told = std::uint64_t(0)](std::uint64_t more) mutable {
            done = std::min(done + more, total);
            // About a thousand reports describe the largest library well.
            if (done != total && done - told < total / 1000 + 1) return;
            told = done;
            report(phase, done, total);
            if (done == total && next) report(*std::exchange(next, std::nullopt));
        };
    }

    std::unique_ptr<LegacySource::Capture> capture(LegacySource::CaptureOptions &reading)
    {
        std::unique_ptr<LegacySource::Capture> source;
        guarded([&] { source = LegacySource::capture(originals(), reading); });
        reading.advanced = {};
        outcome.sourceDigest = nj::getString(source->preview(), "source_digest");
        return source;
    }

    LegacyPreparation preparation(const LegacySource::Capture &source, const std::string &operation) const
    {
        LegacyPreparation command{places.workspace, operation, source.originIdentity(),
            nj::getString(source.preview(), "source_digest"), {}, options.profile};
        command.unattended = true;
        command.progress = [this, told = std::uint64_t(0)](LegacyStep step, std::uint64_t done, std::uint64_t total) mutable {
            if (step == LegacyStep::Verify) return report(Phase::Verify);
            if (done >= told && done - told < total / 1000 + 1) return;
            told = done;
            report(Phase::Write, done, total);
        };
        return command;
    }

    void convert(const std::vector<LegacySource::StoreSurvey> &stores)
    {
        guarded([&] {
            fs::remove_all(places.workspace);
            privateDirectory(places.workspace);
            syncDirectory(places.area);
        });
        std::uint64_t bytes = 0, rows = 0;
        bool older = false;
        for (const auto &store : stores) {
            older = older || (store.present && store.version < LegacySource::newestVersion(store.store));
            bytes += static_cast<std::uint64_t>(store.bytes);
            rows += static_cast<std::uint64_t>(store.rows);
        }
        auto reading = captureOptions(bytes, older);
        const auto source = capture(reading);
        // The lock came with the capture. Only now is the standing certain.
        if (admitStanding()) refuse("busy", "Another adoption of this library has begun.");

        outcome.operation = operationPrefix + nj::randomUuidV4();
        const auto command = preparation(*source, outcome.operation);
        reading.advanced = counter(Phase::Convert, rows);
        CoreResult<Json> prepared;
        guarded([&] {
            prepared = prepareLegacyPair(command, [&] { return LegacySource::convert(*source, command, reading); },
                pairFence(reading), options.stopped);
        });
        reading.advanced = {};
        if (!prepared) coreFailure(prepared.error());
        outcome.generation = nj::getString(*prepared, "generation");
        outcome.preparationDigest = nj::getString(*prepared, "preparation_digest");
        guarded([&] {
            const auto pair = checkedResult(HistoryPath::checked(profileAt(places.preparation(outcome.operation)),
                checkedResult(GenerationId::parse(outcome.generation))));
            outcome.counts = comparePair(*source, command, pair, nj::getString(*prepared, "listener"), options.stopped);
        });
        requireEqual(outcome.counts);
        select(*source, command, reading);
    }

    // Completes a switch that a former run had begun, or takes it back and
    // converts again when its evidence is gone.
    void finish()
    {
        const auto receipt = adoptionReceipt();
        outcome.operation = nj::getString(nj::getObjectOrEmpty(receipt, "input"), "operation");
        outcome.generation = nj::getString(receipt, "generation");
        const auto digest = nj::getString(nj::getObjectOrEmpty(receipt, "input"), "source_digest");
        if (present(places.preparation(outcome.operation) / preparationReceipt) && present(places.workspace / lineageRegistry)) {
            auto reading = captureOptions(0);
            const auto source = capture(reading);
            if (nj::getString(source->preview(), "source_digest") == digest) {
                const auto raw = nj::readFileText(places.adoption.string(), maxReceiptBytes);
                if (!raw) storageFailure("storage", raw.error());
                outcome.preparationDigest = nj::sha256Hex(*raw);
                try {
                    return select(*source, preparation(*source, outcome.operation), reading);
                } catch (const Ended &end) {
                    // The interruption may have spoiled what it left. A new conversion settles it.
                    if (end.status == Status::Stopped) throw;
                }
            }
        }
        undoSwitch();
        const auto stores = survey();
        admitSpace();
        convert(stores);
    }

    void select(const LegacySource::Capture &source, const LegacyPreparation &command,
        const LegacySource::CaptureOptions &reading)
    {
        report(Phase::Switch);
        try {
            guarded([&] { publish(source, command, reading); });
        } catch (const Ended &) {
            // The published selection decides, whatever came after it.
            if (standing() == Standing::Selected) return;
            undoSwitch();
            throw;
        }
    }

    void publish(const LegacySource::Capture &source, const LegacyPreparation &command,
        const LegacySource::CaptureOptions &reading)
    {
        const auto scratch = fs::path(source.path(Store::Library)).parent_path();
        std::optional<Ended> difference;
        const auto selected = selectLegacyPair(command, LegacyCutover::Confirm, outcome.preparationDigest, scratch,
            pairFence(reading),
            // The originals stay locked for the whole run. A tag file that
            // changed since it was read is the next scan's concern.
            [&](const std::string &) { source.recheck(); },
            [&](const AppPaths::Profile &runtime) { initializeRuntime(source, command, runtime, true, reading); },
            [&](const AppPaths::Profile &runtime) {
                LegacySource::retainPlaybackWitnesses(source, command, runtime, reading);
                auto counts = compareRuntime(source, runtime);
                try {
                    requireEqual(counts);
                } catch (const Ended &end) {
                    difference = end;
                    fail(CoreErrorCode::Rejected, end.detail);
                }
                outcome.counts.insert(outcome.counts.end(), counts.begin(), counts.end());
            },
            {}, options.stopped);
        if (difference) throw *difference;
        if (!selected) coreFailure(selected.error());
    }

    // Returns the profile to its original databases. The pair was never
    // selected, so nothing a listener did can be in it. Each step leaves a
    // standing that finish() or a new run understands.
    void undoSwitch()
    {
        guarded([&] {
            if (standing() != Standing::Interrupted) return;
            const auto generation = checkedResult(GenerationId::parse(nj::getString(adoptionReceipt(), "generation"))).text();
            const auto held = places.generations / generation;
            if (present(held)) {
                privateDirectory(places.workspace);
                const auto discarded = places.workspace / ("discarded-" + generation);
                fs::remove_all(discarded);
                fs::rename(held, discarded);
                syncDirectory(places.workspace);
                syncDirectory(places.generations);
            }
            fs::remove(places.adoption);
            syncDirectory(places.generations);
            fs::remove(places.generations / (generation + ".lock"));
        });
    }

    void clean() noexcept
    {
        try {
            const Fd area(::open(places.area.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (area.fd < 0 || ::flock(area.fd, LOCK_EX | LOCK_NB) != 0) return;
            std::error_code ignored;
            fs::remove(places.state, ignored);
            cleanWorkspace();
        } catch (...) {
        }
    }

    // Keeps the lineage registry and the preparation receipt of the adoption.
    // They tell which original row became which record.
    void cleanWorkspace() noexcept
    {
        try {
            const Fd workspace(::open(places.workspace.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (workspace.fd < 0 || ::flock(workspace.fd, LOCK_EX | LOCK_NB) != 0) return;
            const auto kept = places.preparation(storedOperation());
            const auto removeOthers = [](const fs::path &directory, const std::vector<fs::path> &keep) {
                std::vector<fs::path> extra;
                for (const auto &entry : fs::directory_iterator(directory))
                    if (std::ranges::find(keep, entry.path()) == keep.end()) extra.push_back(entry.path());
                std::error_code ignored;
                for (const auto &path : extra) fs::remove_all(path, ignored);
            };
            report(Phase::Clean);
            removeOthers(places.workspace, {places.workspace / lineageRegistry, kept});
            if (present(kept)) removeOthers(kept, {kept / preparationReceipt});
        } catch (...) {
        }
    }
};

}

std::string_view phaseName(Phase phase)
{
    switch (phase) {
    case Phase::Check: return "check";
    case Phase::Copy: return "copy";
    case Phase::Migrate: return "migrate";
    case Phase::Convert: return "convert";
    case Phase::Write: return "write";
    case Phase::Verify: return "verify";
    case Phase::Switch: return "switch";
    case Phase::Clean: return "clean";
    }
    std::abort();
}

std::string_view statusName(Status status)
{
    switch (status) {
    case Status::Upgraded: return "upgraded";
    case Status::AlreadyOnCore: return "already-on-core";
    case Status::NothingToUpgrade: return "nothing-to-upgrade";
    case Status::StaysOnOldStorage: return "stays-on-old-storage";
    case Status::Refused: return "refused";
    case Status::Stopped: return "stopped";
    case Status::Failed: return "failed";
    case Status::Ready: return "ready";
    }
    std::abort();
}

Json Outcome::json() const
{
    Json body{{"schema", "muzaiten-legacy-upgrade/1"}, {"status", std::string(statusName(status))}, {"detail", detail}};
    if (!reason.empty()) body["reason"] = reason;
    auto &held = body["stores"] = Json::object();
    for (const auto &store : stores)
        held[store.name] = Json{{"present", store.present}, {"schema", store.version},
            {"current_schema", store.newest}, {"bytes", store.bytes}};
    if (spaceNeeded) {
        body["space_needed"] = static_cast<std::int64_t>(spaceNeeded);
        body["space_available"] = static_cast<std::int64_t>(spaceAvailable);
    }
    body["absent_folders"] = absentFolders;
    if (!counts.empty()) {
        auto &compared = body["counts"] = Json::object();
        for (const auto &item : counts)
            compared[std::string(item.name)] = Json{{"original", item.original}, {"converted", item.converted}};
    }
    for (const auto &[key, value] : {std::pair{"generation", &generation}, {"operation", &operation},
            {"source_digest", &sourceDigest}, {"preparation_digest", &preparationDigest}})
        if (!value->empty()) body[key] = *value;
    return body;
}

const Count *firstDifference(const std::vector<Count> &counts)
{
    const auto found = std::ranges::find_if(counts, [](const Count &item) { return item.original != item.converted; });
    return found == counts.end() ? nullptr : &*found;
}

fs::path workspace(const AppPaths::Profile &profile)
{
    return Places(profile).workspace;
}

Outcome run(const Options &options)
{
    try {
        return Run(options).execute();
    } catch (const StorePaths::Refusal &refusal) {
        Outcome outcome;
        outcome.status = Status::Refused;
        outcome.reason = "unsafe-profile";
        outcome.detail = std::string(refusal.what()) + " (" + refusal.path + ")";
        return outcome;
    }
}

bool recordOldStorageChoice(const AppPaths::Profile &profile)
{
    try {
        const Places places(profile);
        privateDirectory(places.area);
        Memory memory;
        memory.keptByChoice = true;
        return memory.store(places.state);
    } catch (const Ended &) {
        return false;
    } catch (const StorePaths::Refusal &) {
        return false;
    }
}

LegacyPairFence pairFence(const LegacySource::CaptureOptions &options)
{
    auto sealing = options;
    sealing.advanced = {}; // The pair is no captured source.
    return [sealing](const HistoryPath &path, const std::function<void(const std::string &)> &use) {
        const auto &core = path.corePath();
        const auto pair = fs::path(core.profilePaths().data) / "generations" / core.generationId().text();
        LegacySource::withPairSeal((pair / "core.sqlite").string(), (pair / "history.sqlite").string(), sealing, use);
    };
}

void initializeRuntime(const LegacySource::Capture &source, const LegacyPreparation &command,
    const AppPaths::Profile &runtime, bool ordinaryInstallation, const LegacySource::CaptureOptions &options)
{
    const auto library = (fs::path(runtime.data) / "library.sqlite").string();
    const auto state = (fs::path(runtime.state) / "state.sqlite").string();
    const auto delivery = (fs::path(runtime.state) / "scrobble-delivery.sqlite").string();
    const auto root = StorePaths::absolute(runtime.root);
    for (const auto &file : {library, state, delivery}) StorePaths::checkDatabase(file, root, true);
    {
        // The library's settings mirror binds to the calling thread's event loop.
        nj::EventLoop loop;
        const nj::EventLoopScope scope(&loop);
        ::Database created("legacy-cutover-" + nj::randomUuidV4());
        if (!created.open(library)) StartupStorage::fail("bridge runtime", library, created.lastError());
    }
    LegacySource::copyLibraryScope(source, library, ordinaryInstallation, options);
    if (ordinaryInstallation) LegacySource::copyLibrarySettings(source, library, options);
    LegacySource::stageDeliveryContinuity(source, command, library,
        StoreGeneration::originals(command.home).inputFile(delivery), options);
    {
        const auto settings = SettingsStore::openStorage(state);
        if (!settings.ready) StartupStorage::fail("bridge runtime", state, settings.lastError);
    }
    if (ordinaryInstallation) LegacySource::copyInstallationSettings(source, state, options);
}

} // namespace LegacyUpgrade
