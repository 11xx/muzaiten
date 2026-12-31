#include "app/LegacyUpgrade.h"

#include "app/LegacyConversion.h"
#include "app/LegacyReturn.h"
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

#include <sqlite3.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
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
constexpr auto unpublished = "unpublished";
constexpr int maxUnfinishedAttempts = 3;
constexpr std::uint64_t emptyStoreBytes = 1ULL << 20; // More than any new database takes.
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

// Opens a directory of the upgrade without following links, or returns -1 when
// it is absent. Nothing looks into one that is not private to this user.
int openPrivate(const fs::path &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) return -1;
    struct stat info{};
    if (fd >= 0 && ::fstat(fd, &info) == 0 && info.st_uid == ::geteuid() && !(info.st_mode & 077)) return fd;
    if (fd >= 0) ::close(fd);
    refuse("unsafe-profile", "The upgrade directory must be private and owned by you: " + path.string());
}

void privateDirectory(const fs::path &path)
{
    const bool created = ::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST;
    const Fd directory(created ? openPrivate(path) : -1);
    if (directory.fd < 0) failed("storage", "Cannot create the upgrade directory " + path.string() + ": " + std::strerror(errno));
}

// An unreadable file reads as an empty object.
Json readObject(const fs::path &file)
{
    const auto raw = nj::readFileText(file.string(), maxReceiptBytes);
    if (!raw) return Json::object();
    auto body = nj::parseJsonObject(*raw);
    return body ? std::move(*body) : Json::object();
}

// The files below a directory as the file system knows them. Opening a store
// there changes it, reading a file does not.
std::string treeStamp(const fs::path &root)
{
    std::vector<std::string> entries;
    const auto add = [&](const fs::path &path) {
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0) failed("storage", "Cannot inspect " + path.string());
        entries.push_back(std::format("{}\n{} {} {} {}.{} {}.{}", path.lexically_relative(root).string(), info.st_mode,
            info.st_ino, info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec, info.st_ctim.tv_sec, info.st_ctim.tv_nsec));
    };
    if (!present(root)) return "absent";
    add(root);
    for (const auto &entry : fs::recursive_directory_iterator(root)) add(entry.path());
    std::ranges::sort(entries);
    nj::Sha256Hasher hash;
    for (const auto &entry : entries) hash.update(entry + '\n');
    return hash.finalizeHex();
}

// What earlier runs left for this one. It also proves which working files and
// which begun switch are the upgrade's own: without it they stay as they are.
struct Memory {
    std::string operation, generation; // Of the latest conversion.
    // How far its switch came: unpublished, or the stamp that the bridge runtime
    // had just before the selection was published. Anything else proves nothing.
    std::string runtime;
    bool keptByChoice = false;
    std::string failureVersion, failureReason, failureDetail;
    std::string dismissedVersion, dismissedReason; // Of the outcome that the listener has read.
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
        const auto dismissal = nj::getObjectOrEmpty(body, "dismissed");
        memory.dismissedVersion = nj::getString(dismissal, "version");
        memory.dismissedReason = nj::getString(dismissal, "reason");
        const auto attempt = nj::getObjectOrEmpty(body, "attempt");
        memory.attemptVersion = nj::getString(attempt, "version");
        memory.attempts = nj::getInt(attempt, "count", 0);
        const auto conversion = nj::getObjectOrEmpty(body, "conversion");
        memory.operation = nj::getString(conversion, "operation");
        memory.generation = nj::getString(conversion, "generation");
        memory.runtime = nj::getString(conversion, "runtime");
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
        if (!dismissedVersion.empty()) body["dismissed"] = Json{{"version", dismissedVersion}, {"reason", dismissedReason}};
        if (attempts) body["attempt"] = Json{{"version", attemptVersion}, {"count", attempts}};
        if (!operation.empty())
            body["conversion"] = Json{{"operation", operation}, {"generation", generation}, {"runtime", runtime}};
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

// The disk space below a directory. Files that vanish meanwhile hold none.
std::uint64_t heldBytes(const fs::path &root)
{
    std::uint64_t held = 0;
    std::error_code ignored;
    for (fs::recursive_directory_iterator entry(root, ignored), end; !ignored && entry != end; entry.increment(ignored))
        if (struct stat info{}; ::lstat(entry->path().c_str(), &info) == 0)
            held += static_cast<std::uint64_t>(info.st_blocks) * 512;
    return held;
}

// The copy of the originals, the staged records, the assignments and the pair
// exist at the same time. Their size follows the number of rows, with the
// length of texts showing in the size of the originals.
std::uint64_t spaceNeeded(const std::vector<LegacySource::StoreSurvey> &stores)
{
    std::uint64_t needed = 65ULL << 20;
    for (const auto &store : stores) {
        const auto bytes = store.present ? static_cast<std::uint64_t>(store.bytes) : emptyStoreBytes;
        // An absent store is created first, an older one is migrated on its copy.
        const bool grows = !store.present || store.version < LegacySource::newestVersion(store.store);
        needed += (grows ? 3 : 2) * bytes + 6 * 1024 * static_cast<std::uint64_t>(store.rows);
        // The ledger repeats a listen for each service. It is verified on a copy.
        if (store.deliveries)
            needed += 2 * static_cast<std::uint64_t>(store.deliveries) * (bytes / static_cast<std::uint64_t>(std::max<std::int64_t>(store.rows, 1)));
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
            guarded([&] { options.checkOnly ? check() : upgrade(); });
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
            if (issue.error == LegacySource::spaceMissing) refuse("space", detail);
            if (issue.store == "go-back") refuse("interrupted-return", detail);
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
        // A failed step may have removed its files again, so the whole need counts.
        const auto own = heldBytes(places.workspace) + heldBytes(places.generations / memory.generation);
        // A condition of the disk, not of the library: the next start looks again.
        if (availableSpace(options.profile.data) + own < std::max<std::uint64_t>(outcome.spaceNeeded, 16ULL << 20)
            || availableSpace(options.profile.state) < emptyStoreBytes
            || std::ranges::any_of(std::array{"disk is full", "disk limit", "No space left", "quota exceeded"},
                [&](const char *said) { return detail.contains(said); }))
            refuse("disk-full", "The disk filled up during the upgrade. " + detail);
        failed(std::move(reason), std::move(detail));
    }

    [[noreturn]] static void stopped()
    {
        throw Ended{Status::Stopped, "stopped", "The upgrade was stopped. The old library stays in use."};
    }

    StoreGeneration originals() const { return StoreGeneration::originals(options.profile); }

    enum class Standing { Original, Selected, Interrupted, RolledBack };
    [[noreturn]] static void damaged(const std::string &found, const std::string &path)
    {
        refuse("damaged-selection", "The library selection is damaged: " + found + " (" + path + "). Nothing was changed.");
    }

    // Reads the selection as the player does.
    Standing standing() const
    {
        using enum StoreGeneration::LegacyAdoption;
        const auto &profile = options.profile;
        try {
            switch (StoreGeneration::legacyAdoption(profile)) {
            case None:
                if (!present(places.selected)) return Standing::Original;
                checkedResult(HistoryPath::validateNonLegacySelection(profile,
                    checkedResult(HistoryPath::readSelectedGeneration(profile))));
                return Standing::Selected;
            case Interrupted: return Standing::Interrupted;
            case Active:
            case Settled: return Standing::Selected;
            case RolledBack: return Standing::RolledBack;
            }
        } catch (const StorePaths::Refusal &refusal) {
            damaged(refusal.what(), refusal.path);
        } catch (const Failure &failure) {
            damaged(failure.error.detail, places.selected.string());
        }
        std::abort();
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
        bool returning = false;
        guarded([&] { returning = LegacyReturn::interrupted(options.profile); });
        if (returning)
            refuse("interrupted-return", "A return to the older library was interrupted. Run legacy-bridge go-back again first.");
        switch (standing()) {
        case Standing::Selected:
            if (!selectedOpens())
                throw Ended{Status::AlreadyOnCore, "not-checked", "This library is already on the new storage. "
                    "It is in use or was closed, so it could not be checked."};
            clean();
            throw Ended{Status::AlreadyOnCore, {}, "This library is already on the new storage."};
        case Standing::RolledBack:
            if (!options.requested) staysOld();
            refuse("rolled-back", "This library went back to the old storage with legacy-bridge rollback. "
                "Select the retained library again with legacy-bridge resume.");
        case Standing::Interrupted: {
            const auto receipt = adoptionReceipt();
            const auto input = nj::getObjectOrEmpty(receipt, "input");
            const auto held = places.generations / nj::getString(receipt, "generation");
            if (!nj::getBool(input, "unattended", false))
                refuse("reviewed-adoption", "A reviewed adoption is unfinished. Repeat its legacy-bridge confirm command ("
                    + held.string() + ").");
            if (memory.operation != nj::getString(input, "operation") || memory.generation != held.filename() || memory.runtime.empty()
                || present(places.generations / legacySettledName))
                keep(held, "The record of an unfinished switch is missing");
            if (!runtimeUnused()) keep(held, "The library has been opened since it was prepared");
            return true;
        }
        case Standing::Original:
            if (!present(places.generations)) break;
            for (const auto &entry : fs::directory_iterator(places.generations))
                if (GenerationId::parse(entry.path().filename().string()) && entry.is_directory())
                    keep(entry.path(), "Its adoption receipt is missing");
            break;
        }
        if (keepsOldStorage() && !options.requested) staysOld();
        return false;
    }

    // Whether the listener wants the old storage. Every record of such a choice
    // is asked here. A rollback of a retained pair has its own standing.
    bool keepsOldStorage() const { return memory.keptByChoice || LegacyReturn::keepsOlderLibrary(options.profile); }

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

    // What a run removes first counts as free.
    void admitSpace(std::uint64_t removable = 0)
    {
        const auto require = [](std::uint64_t needed, const fs::path &folder, std::uint64_t found) {
            if (found < needed)
                refuse("space", std::format("The upgrade needs {} of free space in {} and finds {}.",
                    sizeText(needed), folder.string(), sizeText(found - found % (1ULL << 20))));
        };
        fs::path state = options.profile.state;
        while (!present(state)) state = state.parent_path();
        outcome.spaceAvailable = availableSpace(options.profile.data) + removable;
        require(outcome.spaceNeeded, options.profile.data, outcome.spaceAvailable);
        require(emptyStoreBytes, state, availableSpace(state));
    }

    void check()
    {
        report(Phase::Check);
        memory = Memory::read(places.state);
        const bool unfinished = admitStanding();
        if (!unfinished) admitEarlierFailure();
        survey();
        const Fd held(openPrivate(places.workspace));
        admitSpace(held.fd < 0 ? 0 : heldBytes(places.workspace));
        outcome.status = Status::Ready;
        outcome.detail = unfinished ? "A begun upgrade would be finished." : "The upgrade can start.";
    }

    void upgrade()
    {
        report(Phase::Check);
        memory = Memory::read(places.state);
        bool unfinished = admitStanding();
        std::vector<LegacySource::StoreSurvey> stores;
        if (!unfinished) {
            admitEarlierFailure();
            stores = survey();
            // Otherwise the space is measured after the cleaning.
            if (!present(places.workspace)) admitSpace();
        }
        privateDirectory(places.area);
        const Fd area(::open(places.area.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (area.fd < 0 || ::flock(area.fd, LOCK_EX | LOCK_NB) != 0)
            refuse("busy", "Another upgrade of this library is running.");
        // Another run may have ended between the first look and the lock.
        memory = Memory::read(places.state);
        unfinished = admitStanding();
        if (!unfinished) {
            admitEarlierFailure();
            // A new selection would hide how far an earlier return came.
            guarded([&] { LegacyReturn::completeRecord(options.profile); });
        }

        const bool sameVersion = memory.attemptVersion == muzaiten::buildVersion;
        const bool tooMany = !options.requested && sameVersion && memory.attempts >= maxUnfinishedAttempts;
        memory.attempts = sameVersion && !tooMany && !options.requested ? memory.attempts + 1 : 1;
        memory.attemptVersion = muzaiten::buildVersion;
        try {
            if (tooMany) {
                if (unfinished) undoSwitch();
                failed("interrupted", std::format("The upgrade ended unexpectedly {} times.", maxUnfinishedAttempts));
            }
            remember();
            if (unfinished) finish();
            else convert(stores.empty() ? survey() : stores);
        } catch (const Ended &end) {
            throw close(end);
        }
        outcome.status = Status::Upgraded;
        outcome.detail = "This library is now on the new storage. The old databases are unchanged.";
        // The library is selected. Working files that resist are removed at a later start.
        try {
            settle();
        } catch (...) {
        }
    }

    // Records how a run ended that did not select the pair.
    Ended close(Ended end)
    {
        // A begun switch keeps every library closed. A busy profile leaves it
        // for the next run, and so does a pair that has to stay.
        if (end.status != Status::Refused) {
            try {
                undoSwitch();
            } catch (const Ended &other) {
                if (other.status == Status::Refused && other.reason != "busy") end = other;
            }
        }
        try {
            if (standing() == Standing::Original) cleanWorkspace(false);
        } catch (...) {
        }
        memory.attempts = 0;
        if (end.status == Status::Failed) {
            memory.failureVersion = muzaiten::buildVersion;
            memory.failureReason = end.reason;
            memory.failureDetail = end.detail;
        }
        (void)memory.store(places.state);
        return end;
    }

    // The operation that the state file names as this upgrade's own.
    LegacyPreparation own() const { return {places.workspace, memory.operation, {}, {}, {}, options.profile}; }

    void remember() const
    {
        if (!memory.store(places.state))
            storageFailure("storage", "Cannot write " + places.state.string() + ": " + std::strerror(errno));
    }

    // Notes what the next run may take for its own, before it exists.
    void own(const std::string &operation, const std::string &generation, const std::string &runtime = unpublished)
    {
        memory.operation = operation;
        memory.generation = generation;
        memory.runtime = runtime;
        remember();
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
            cleanWorkspace(false);
            admitSpace();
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
        own(outcome.operation, {});
        const auto command = preparation(*source, outcome.operation);
        const StorePaths::UpgradeStaging staging(places.workspace, places.preparation(outcome.operation).filename().string());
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
        privateDirectory(places.workspace);
        // A pair whose selection may have been published is never written again.
        if (memory.runtime == unpublished && present(places.preparation(outcome.operation) / preparationReceipt)
            && present(places.workspace / lineageRegistry)) {
            const StorePaths::UpgradeStaging staging(places.workspace, places.preparation(outcome.operation).filename().string());
            auto reading = captureOptions(0);
            const auto source = capture(reading);
            if (nj::getString(source->preview(), "source_digest") == digest) {
                const auto raw = nj::readFileText(places.adoption.string(), maxReceiptBytes);
                if (!raw) storageFailure("storage", raw.error());
                outcome.preparationDigest = nj::sha256Hex(*raw);
                try {
                    return select(*source, preparation(*source, outcome.operation), reading);
                } catch (const Ended &end) {
                    // What failed was taken back. A new conversion settles it.
                    if (end.status != Status::Failed) throw;
                }
            }
        }
        undoSwitch();
        convert(survey());
    }

    void select(const LegacySource::Capture &source, const LegacyPreparation &command,
        const LegacySource::CaptureOptions &reading)
    {
        own(command.operation, outcome.generation);
        report(Phase::Switch);
        try {
            guarded([&] { publish(source, command, reading); });
        } catch (const Ended &end) {
            // The published selection decides, whatever came after it.
            if (standing() == Standing::Selected) return;
            if (end.reason != "busy") undoSwitch();
            throw;
        }
    }

    void publish(const LegacySource::Capture &source, const LegacyPreparation &command,
        const LegacySource::CaptureOptions &reading)
    {
        const auto scratch = fs::path(source.path(Store::Library)).parent_path();
        std::optional<Ended> difference;
        std::optional<fs::path> finished;
        const auto selected = selectLegacyPair(command, LegacyCutover::Confirm, outcome.preparationDigest, scratch,
            pairFence(reading),
            // The originals stay locked for the whole run. A tag file that
            // changed since it was read is the next scan's concern.
            [&](const std::string &) {
                source.recheck();
                if (finished) own(command.operation, outcome.generation, treeStamp(*finished));
            },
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
                finished = runtime.root;
            },
            {}, options.stopped);
        if (difference) throw *difference;
        if (!selected) coreFailure(selected.error());
    }

    // Whether the bridge runtime is as this upgrade left it. Its state is noted
    // just before the selection is published. Before that nothing could open the pair.
    bool runtimeUnused() const
    {
        return memory.runtime == unpublished || memory.runtime == treeStamp(places.generations / memory.generation / "bridge-runtime");
    }

    [[noreturn]] void keep(const fs::path &place, const std::string &found) const
    {
        refuse("unproven-switch", "A new library is present that is not selected, and it may hold your changes. " + found
            + ". It stays in " + place.string() + " and nothing was changed.");
    }

    // Returns the profile to its original databases. Moves the pair away only
    // with proof that it is this upgrade's own and was never opened.
    void undoSwitch()
    {
        if (standing() != Standing::Interrupted) return;
        privateDirectory(places.workspace);
        guarded([&] {
            const auto undone = withdrawLegacyPair(own(), memory.generation,
                pairFence({}), [&] { return runtimeUnused(); });
            if (!undone && undone.error().code == CoreErrorCode::RecoveryRequired)
                keep(places.generations / memory.generation, undone.error().detail);
            checkedResult(undone);
        });
    }

    // Looks for all that the player needs to start and opens the selected pair
    // as it does. False while only its owner can.
    bool selectedOpens() const
    {
        try {
            const auto selected = checkedResult(HistoryPath::readSelectedGeneration(options.profile));
            const auto pair = checkedResult(HistoryPath::checked(options.profile, selected.generation));
            if (const auto anchor = StoreGeneration::legacyAdoptionAnchor(options.profile, selected.generation.text()); !anchor.empty()) {
                const auto runtime = StoreGeneration::bridgeRuntimeProfile(options.profile, anchor);
                std::vector needed{fs::path(runtime.data) / "library.sqlite", fs::path(runtime.state) / "state.sqlite"};
                if (nj::getBool(adoptionReceipt(), "delivery_continuity", false))
                    needed.push_back(fs::path(runtime.state) / "scrobble-delivery.sqlite");
                for (const auto &file : needed)
                    if (const auto info = StorePaths::privateFile(file); !info || !info->st_size)
                        damaged("A database of the new library is missing", file.string());
            }
            checkedResult(CoreStore::open(pair.corePath()));
            checkedResult(HistoryStore::open(pair));
            return true;
        } catch (const Failure &failure) {
            // A reader cannot create the WAL index that a clean close or a backup left out.
            if (failure.error.code == CoreErrorCode::Busy || failure.error.sqliteResult == SQLITE_CANTOPEN) return false;
            damaged(failure.error.detail, places.generations.string());
        } catch (const StorePaths::Refusal &refusal) {
            damaged(refusal.what(), refusal.path);
        }
    }

    // Finishes the cleaning of an upgrade that ended after its switch.
    void clean() noexcept
    {
        try {
            if (options.checkOnly || !present(places.state)) return;
            const Fd area(openPrivate(places.area));
            if (area.fd < 0 || ::flock(area.fd, LOCK_EX | LOCK_NB) != 0) return;
            memory = Memory::read(places.state);
            settle();
        } catch (...) {
        }
    }

    void settle()
    {
        report(Phase::Clean);
        cleanWorkspace(true);
        fs::remove(places.state);
    }

    // The receipt that an earlier upgrade kept, alone in its directory.
    static bool keptRecord(const fs::path &path)
    {
        const auto input = nj::getObjectOrEmpty(readObject(path / preparationReceipt), "input");
        return nj::getBool(input, "unattended", false) && path.filename() == "prepared-" + nj::getString(input, "operation")
            && std::ranges::distance(fs::directory_iterator(path), fs::directory_iterator()) == 1;
    }

    // Removes the working files that carry this upgrade's marks: its operation
    // and its generation from the state file, the owner record of a staged pair
    // and the marker of a private copy. Anything else stays and is reported.
    // The registry and the receipt tell which original row became which record.
    void cleanWorkspace(bool keepRecords)
    {
        const Fd held(openPrivate(places.workspace));
        if (held.fd < 0) return;
        LegacySource::removeScratch(places.workspace.string());
        const auto preparation = places.preparation(memory.operation);
        if (!memory.operation.empty()) checkedResult(discardLegacyPreparation(own()));
        std::vector<fs::path> entries;
        for (const auto &entry : fs::directory_iterator(places.workspace)) entries.push_back(entry.path());
        std::ranges::sort(entries);
        outcome.leftAlone.clear();
        for (const auto &path : entries) {
            const auto name = path.filename().string();
            const bool registry = name == lineageRegistry || name == std::string(lineageRegistry) + "-journal";
            const bool own = registry || (!memory.operation.empty() && path == preparation
                    && !present(path / "data/generations/selected.cbor"))
                || (!memory.generation.empty() && name == "discarded-" + memory.generation);
            if (own && keepRecords && registry) continue;
            if (registry && !fs::is_regular_file(fs::symlink_status(path)))
                refuse("unsafe-profile", "The upgrade's register is not a regular file: " + path.string());
            if (own && keepRecords && path == preparation) {
                for (const auto *part : {"data", "state", "cache", "config"}) fs::remove_all(path / part);
            } else if (own) {
                fs::remove_all(path);
            } else if (!keptRecord(path)) {
                outcome.leftAlone.push_back(path.string());
            }
        }
        (void)::rmdir(places.workspace.c_str());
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
    if (!leftAlone.empty()) body["left_alone"] = leftAlone;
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

namespace {

bool amend(const AppPaths::Profile &profile, const std::function<void(Memory &)> &change)
{
    try {
        const Places places(profile);
        privateDirectory(places.area);
        auto memory = Memory::read(places.state);
        change(memory);
        return memory.store(places.state);
    } catch (const Ended &) {
        return false;
    } catch (const StorePaths::Refusal &) {
        return false;
    }
}

} // namespace

bool recordOldStorageChoice(const AppPaths::Profile &profile)
{
    return amend(profile, [](Memory &memory) { memory.keptByChoice = true; });
}

bool recordDismissal(const AppPaths::Profile &profile, const std::string &reason)
{
    return amend(profile, [&](Memory &memory) {
        memory.dismissedVersion = muzaiten::buildVersion;
        memory.dismissedReason = reason;
    });
}

bool dismissed(const AppPaths::Profile &profile, const std::string &reason)
{
    const auto memory = Memory::read(Places(profile).state);
    return memory.dismissedVersion == muzaiten::buildVersion && memory.dismissedReason == reason;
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
