#include "app/LegacyReturn.h"

#include "app/AppPaths.h"
#include "app/LegacyReturnChanges.h"
#include "app/LegacySource.h"
#include "app/StartupStorage.h"
#include "app/StorePathChecks.h"
#include "core/ConsoleWriter.h"
#include "core/FileIdentity.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "domain/CoreSql.h"
#include "domain/LegacyConstants.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "scrobble/ListenHistoryStore.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace LegacyReturn {

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using muzaiten::native::Json;
using LegacySource::Store;
using Sql = muzaiten::domain::detail::Database;
using muzaiten::domain::detail::Query;

constexpr auto noteName = "legacy-return.json";
constexpr auto noteSchema = "muzaiten-legacy-return/1";
constexpr auto reportName = "report.json";
constexpr auto reportSchema = "muzaiten-legacy-go-back/1";
constexpr std::string_view selectorName = "selected.cbor";
constexpr std::array<std::string_view, 4> suffixes{"", "-wal", "-shm", "-journal"};

StepHook stepHook;

void step(std::string_view name)
{
    if (stepHook) stepHook(name);
}

[[noreturn]] void refuse(const fs::path &path, const std::string &reason)
{
    throw StartupStorage::Failure({{{"go-back", path.string(), reason, true}}, "legacy-return"});
}

[[noreturn]] void refuseErrno(const fs::path &path, const std::string &reason)
{
    refuse(path, reason + ": " + std::strerror(errno));
}

template<class Call>
void require(const fs::path &path, Call result)
{
    if (!result) refuse(path, result.error());
}

bool present(const fs::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) == 0) return true;
    if (errno == ENOENT || errno == ENOTDIR) return false;
    refuseErrno(path, "Cannot inspect the installation");
}

// Every rename is durable before the next one starts.
void move(const fs::path &from, const fs::path &to)
{
    if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) != 0)
        refuseErrno(from, "Cannot move it to " + to.string());
    require(to, nj::fsyncDir(to.parent_path()));
    if (from.parent_path() != to.parent_path()) require(from, nj::fsyncDir(from.parent_path()));
}

void syncFile(const fs::path &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    const bool synced = fd >= 0 && ::fsync(fd) == 0;
    const int problem = errno;
    if (fd >= 0) ::close(fd);
    errno = problem;
    if (!synced) refuseErrno(path, "Cannot save the updated copy");
}

void createDirectory(const fs::path &path)
{
    require(path, nj::ensurePrivateDir(path));
    require(path, nj::fsyncDir(path.parent_path()));
}

struct Place {
    Store store;
    fs::path live;    // Where the older player opens it.
    fs::path archive; // A directory on the same filesystem.
    fs::path original() const { return archive / "originals" / live.filename(); }
    fs::path updated() const { return archive / "updated" / live.filename(); }
};

struct Layout {
    fs::path data, note, generations, archive;
    std::array<Place, 4> places;
    fs::path retired() const { return archive / "generations"; }
    fs::path stateArchive() const { return places.back().archive; }
    std::string originals() const { return (archive / "originals").string() + " and " + (stateArchive() / "originals").string(); }

    Layout(const AppPaths::Profile &profile, const std::string &name)
        : data(profile.data), note(data / noteName), generations(data / "generations"), archive(data / name),
          places{Place{Store::Library, data / "library.sqlite", archive},
              Place{Store::Playlists, data / "playlists.sqlite", archive},
              Place{Store::History, data / "history.sqlite", archive},
              Place{Store::State, fs::path(profile.state) / "state.sqlite", fs::path(profile.state) / name}}
    {
    }
};

// The record holds what a later run needs to finish or repair, and no names.
std::optional<Json> readNote(const fs::path &path)
{
    if (!present(path)) return {};
    const auto raw = nj::readFileText(path, 4 * 1024 * 1024);
    auto note = nj::parseJsonObject(raw.value_or(std::string()));
    if (!note || nj::getString(*note, "schema") != noteSchema || !nj::getString(*note, "archive").starts_with("go-back-")
        || nj::getString(*note, "archive").contains('/'))
        refuse(path, "The record of an earlier return to the older library cannot be read");
    return std::move(*note);
}

bool pending(const std::optional<Json> &note)
{
    return note && !nj::getBool(*note, "complete", false);
}

struct stat inspected(const fs::path &path)
{
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) refuseErrno(path, "Cannot inspect the installation");
    return info;
}

// Tells an untouched copy from one a player has written to.
std::string stamp(const fs::path &path)
{
    const auto info = inspected(path);
    return std::format("{}:{}:{}:{}", info.st_ino, info.st_size, info.st_mtim.tv_sec, info.st_mtim.tv_nsec);
}

// What a later run compares before it touches anything.
Json newNote(const Layout &layout, const std::string &selected)
{
    const auto live = inspected(layout.generations);
    Json copies = Json::array();
    for (const auto &place : layout.places) copies.push_back(stamp(place.updated()));
    return {{"schema", noteSchema}, {"complete", false}, {"archive", layout.archive.filename().string()},
        {"state_archive", layout.stateArchive().string()}, {"generations", layout.retired().string()},
        {"selected", selected}, {"device", std::to_string(live.st_dev)}, {"inode", std::to_string(live.st_ino)},
        {"copies", std::move(copies)}};
}

// Whether the exchange behind a pending record happened. It did when the archive
// holds the newer library. It did not when the newer library is still the very
// directory the record was written for. Every other state is refused: moved
// folders, other directories and a later upgrade all look alike from here.
bool switched(const Layout &layout, const Json &note)
{
    for (const auto &[key, place] : {std::pair{"generations", layout.retired()}, {"state_archive", layout.stateArchive()}})
        if (const auto needed = nj::getString(note, key); fs::path(needed).lexically_normal() != place.lexically_normal())
            refuse(layout.note, "An earlier return was interrupted with other directories. Run go-back again with the "
                "ones that hold " + fs::path(needed).parent_path().string());
    const auto holds = [&](const fs::path &generations) {
        return present(generations / selectorName) && present(generations / nj::getString(note, "selected"));
    };
    bool untouched = holds(layout.generations);
    if (untouched) {
        const auto live = inspected(layout.generations);
        untouched = nj::getString(note, "inode") == std::to_string(live.st_ino)
            && muzaiten::fs_identity::deviceStringsMatchPersisted(nj::getString(note, "device"), std::to_string(live.st_dev));
    }
    const bool retired = holds(layout.retired());
    if (retired == untouched || !present(layout.archive) || !present(layout.stateArchive()))
        refuse(layout.note, "An earlier return was interrupted, and its folders are not where it left them. Nothing was "
            "changed. Put them back and run go-back again: " + layout.retired().string() + " and "
            + layout.stateArchive().string());
    return retired;
}

void writeNote(const Layout &layout, const Json &note)
{
    require(layout.note, nj::atomicWriteFile(layout.note, nj::dumpJson(note, 2), 0600));
}

// The one switch between the two sides. Without its directory of generations a
// profile opens the older databases.
void retireNewerLibrary(const Layout &layout)
{
    move(layout.generations, layout.retired());
}

void removeStaging(const Layout &layout)
{
    for (const auto &place : layout.places) {
        std::error_code ignored;
        fs::remove_all(place.archive / "updated", ignored);
        fs::remove(place.archive / "originals", ignored);
        fs::remove(place.archive / reportName, ignored);
        fs::remove(place.archive, ignored);
    }
}

// Puts every original back, once switched() has denied the switch. Safe to repeat
// after any interruption, because an original in the archive always outranks the
// untouched copy that stands in its place.
void undo(const Layout &layout, const Json &note)
{
    const auto file = [](const fs::path &main, std::string_view suffix) { return fs::path(main.string() + std::string(suffix)); };
    const auto copies = nj::getArrayOrEmpty(note, "copies");
    for (std::size_t i = 0; i < layout.places.size(); ++i) {
        const auto &place = layout.places[i];
        const bool original = present(place.original()), live = present(place.live);
        if (!original && !live)
            refuse(place.live, "An older database is missing here and in " + place.original().string());
        const auto log = file(place.live, "-wal");
        if (original && live && (i >= copies.size() || copies[i] != Json(stamp(place.live))
                || (present(log) && inspected(log).st_size > 0)))
            refuse(place.live, "This database changed after the interrupted return put it here. Put "
                + layout.retired().string() + " back if you moved it. Otherwise move this file out of the way and run "
                "go-back again.");
    }
    for (const auto &place : layout.places) {
        if (!present(place.original())) continue;
        // An updated copy goes with its companions, the main file last. Without
        // one, the companions standing there still belong to the original.
        if (present(place.live)) {
            for (auto suffix = suffixes.rbegin(); suffix != suffixes.rend(); ++suffix)
                if (::unlink(file(place.live, *suffix).c_str()) != 0 && errno != ENOENT)
                    refuseErrno(place.live, "Cannot remove the updated copy");
            require(place.live, nj::fsyncDir(place.live.parent_path()));
        }
        for (auto suffix = suffixes.rbegin(); suffix != suffixes.rend(); ++suffix)
            if (present(file(place.original(), *suffix))) move(file(place.original(), *suffix), file(place.live, *suffix));
    }
    if (::unlink(layout.note.c_str()) != 0 && errno != ENOENT) refuseErrno(layout.note, "Cannot clear the record");
    require(layout.note, nj::fsyncDir(layout.data));
    removeStaging(layout);
}

Json finish(const Layout &layout, Json note)
{
    for (const auto &place : layout.places) {
        std::error_code ignored;
        fs::remove_all(place.archive / "updated", ignored);
    }
    note["complete"] = true;
    try {
        require(layout.archive, nj::atomicWriteFile(layout.archive / noteName, nj::dumpJson(note, 2), 0600));
        writeNote(layout, note);
    } catch (const StartupStorage::Failure &failure) {
        refuse(layout.note, std::string(present(layout.generations / selectorName) ? "An earlier return happened"
            : "The older library is in use again") + ". Only its record could not be completed: "
            + failure.report.issues.front().error + ". Run go-back again to complete it. The older databases as they were "
            "at the upgrade are in " + layout.originals());
    }
    step("finished");
    const auto raw = nj::readFileText(layout.archive / reportName, 4 * 1024 * 1024);
    return nj::parseJsonObject(raw.value_or(std::string())).value_or(Json{
        {"schema", reportSchema}, {"ok", true}, {"preview", false}, {"archive", layout.archive.string()},
        {"state_archive", layout.stateArchive().string()}});
}

void exchange(const Layout &layout, const Json &note)
{
    try {
        writeNote(layout, note);
        step("recorded");
        for (const auto &place : layout.places) {
            const auto name = place.live.stem().string();
            for (const auto suffix : suffixes) {
                const auto live = fs::path(place.live.string() + std::string(suffix));
                if (present(live)) move(live, fs::path(place.original().string() + std::string(suffix)));
            }
            step(name + "-set-aside");
            move(place.updated(), place.live);
            step(name + "-replaced");
        }
        retireNewerLibrary(layout);
    } catch (const std::exception &) {
        if (!switched(layout, note)) undo(layout, note);
        throw;
    }
    step("switched");
}

// Opening a database brings it to the current schema, which going back needs
// to write listens and playlists the way the older player does.
void openWithOlderPlayer(OlderStores &older)
{
    {
        const Sql library(older.library, false);
        Query aliases(library, "SELECT alias_folded FROM genre_aliases");
        while (aliases.next()) older.genreAliases.emplace(aliases.text(0));
    }
    ::Database library("go-back-" + nj::randomUuidV4());
    if (!library.open(older.library)) StartupStorage::fail("library", older.library, library.lastError());
    PlaylistDatabase playlists("go-back-" + nj::randomUuidV4());
    if (!playlists.open(older.playlists)) StartupStorage::fail("playlists", older.playlists, playlists.lastError());
    ListenHistoryStore history(older.history);
    if (!history.isOpen()) StartupStorage::fail("history", older.history, history.lastError());
    SettingsStore state(older.state);
    if (!state.isOpen()) StartupStorage::fail("state", older.state, state.lastError());
}

void checkCopy(const fs::path &path)
{
    const Sql db(path, true);
    {
        Query pages(db, "PRAGMA integrity_check");
        if (!pages.next() || pages.text(0) != "ok") refuse(path, "The updated copy failed its integrity check");
        if (Query(db, "PRAGMA foreign_key_check").next()) refuse(path, "The updated copy has an orphaned row");
    }
    db.exec("PRAGMA wal_checkpoint(TRUNCATE)");
}

std::string copyInto(const fs::path &source, const fs::path &directory)
{
    const auto target = directory / source.filename();
    for (const auto suffix : {"", "-wal"}) {
        const auto from = fs::path(source.string() + suffix);
        const auto info = StorePaths::privateFile(from);
        if (!info) {
            if (*suffix) continue;
            refuse(from, "The upgraded library is incomplete");
        }
        if (!StorePaths::copyStoreFileToScratch(from, *info, fs::path(target.string() + suffix)))
            refuseErrno(from, "Cannot copy it for inspection");
    }
    return target.string();
}

class DirectoryLock {
public:
    explicit DirectoryLock(const fs::path &path) : m_fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC))
    {
        if (m_fd >= 0 && ::flock(m_fd, LOCK_EX | LOCK_NB) == 0) return;
        if (m_fd >= 0) ::close(m_fd);
        refuse(path, "Close Muzaiten and its offline tools first");
    }
    ~DirectoryLock() { ::close(m_fd); }
    DirectoryLock(const DirectoryLock &) = delete;
    DirectoryLock &operator=(const DirectoryLock &) = delete;

private:
    int m_fd;
};

Json report(const Changes &changes, bool preview)
{
    auto result = changes.json();
    result["schema"] = reportSchema;
    result["ok"] = true;
    result["preview"] = preview;
    result["text"] = changes.text();
    return result;
}

struct Opened {
    std::unique_ptr<LegacySource::Capture> source;
    Changes changes;
    fs::path path(Store store) const { return source->path(store); }
};

Opened prepare(const StoreGeneration &generation, const Layout &layout, const std::function<bool()> &stopped)
{
    using namespace muzaiten::domain;
    const auto &profile = generation.profile();
    for (const auto &place : layout.places)
        if (!present(place.live))
            refuse(place.live, "The older library is gone, so there is nothing to go back to. The current library keeps "
                "working. Put the four older databases back as they were at the upgrade to try again.");
    LegacySource::CaptureOptions options;
    options.stopped = stopped;
    options.retainOwners = true;
    Opened opened{LegacySource::capture(generation, options), {}};

    const auto selected = HistoryPath::readSelectedGeneration(profile);
    if (!selected) refuse(layout.generations, "The older library is already in use");
    for (const auto *pending : {".muzaiten-restore.owner", ".muzaiten-restore.owner.tmp"})
        if (present(layout.generations / pending))
            refuse(layout.generations / pending, "Finish the pending checkpoint operation first");
    const auto receiptPath = layout.generations / legacyAdoptionName;
    if (!present(receiptPath)) refuse(layout.generations, "This library did not come from an upgrade");
    const auto anchor = StoreGeneration::legacyAdoptionAnchor(profile, selected->generation.text());
    const auto raw = nj::readFileText(receiptPath, 1024 * 1024);
    const auto receipt = nj::parseJsonObject(raw.value_or(std::string()));
    if (!receipt) refuse(receiptPath, "Invalid legacy adoption receipt");
    if (nj::getString(nj::getObjectOrEmpty(*receipt, "input"), "source_digest")
        != nj::getString(opened.source->preview(), "source_digest"))
        refuse(layout.data, "The older library changed after the upgrade ("
            + LegacySource::changedSinceAdoption(generation, *opened.source)
            + "), so the changes made since cannot be told apart. Both libraries stay. The current library keeps working. "
            "Put the four older databases back as they were at the upgrade to try again, or use legacy-bridge rollback to open the older library without the newer changes.");

    const auto anchorId = detail::checkedResult(GenerationId::parse(anchor));
    const auto selectedPath = detail::checkedResult(HistoryPath::checked(profile, selected->generation));
    const auto adoptedPath = detail::checkedResult(HistoryPath::checked(profile, anchorId));
    const auto runtime = StoreGeneration::bridgeRuntimeProfile(profile, anchor);
    const auto scratch = nj::ScopedTempDir::create(profile.cache, "go-back");
    if (!scratch) refuse(profile.cache, "Cannot create private scratch space");
    std::vector<HistoryPath> others;
    for (const auto &entry : fs::directory_iterator(layout.generations)) {
        const auto id = GenerationId::parse(entry.path().filename().string());
        if (!id || id->text() == selected->generation.text()) continue;
        if (auto path = HistoryPath::checked(profile, *id); path && path->storesExist()) others.push_back(std::move(*path));
    }
    NewerStores newer{selectedPath, adoptedPath, std::move(others), *receipt,
        copyInto(fs::path(runtime.data) / "library.sqlite", scratch->path()),
        copyInto(fs::path(runtime.state) / "state.sqlite", scratch->path()), {}, {}, {}, {}, profile.root.empty()};
    if (nj::getBool(*receipt, "delivery_continuity", false))
        newer.deliveries = copyInto(fs::path(runtime.state) / "scrobble-delivery.sqlite", scratch->path());
    newer.features = generation.features(false);

    OlderStores older{opened.path(Store::Library), opened.path(Store::Playlists), opened.path(Store::History),
        opened.path(Store::State), {}, {}, {}};
    if (const auto held = fs::path(runtime.state) / "extensions.sqlite"; present(held))
        newer.extensions = copyInto(held, scratch->path());
    if (const auto held = fs::path(profile.state) / "extensions.sqlite"; present(held)) {
        const auto directory = fs::path(scratch->path()) / "older";
        createDirectory(directory);
        older.extensions = copyInto(held, directory);
    }
    if (!newer.settingsCopied) {
        newer.radioProfiles = (fs::path(runtime.config) / "radio-profiles.json").string();
        older.radioProfiles = (fs::path(profile.config) / "radio-profiles.json").string();
    }
    openWithOlderPlayer(older);
    opened.changes = carryChanges(older, newer, stopped);
    for (const auto *path : {&older.library, &older.playlists, &older.history, &older.state}) checkCopy(*path);
    return opened;
}

void stage(const Layout &layout, const Opened &opened, const Json &report)
{
    for (const auto &place : layout.places) {
        createDirectory(place.archive);
        createDirectory(place.archive / "originals");
        createDirectory(place.archive / "updated");
        const auto source = opened.path(place.store);
        const auto info = StorePaths::privateFile(source);
        struct stat original{};
        if (!info || present(source.string() + "-wal") || ::lstat(place.live.c_str(), &original) != 0)
            refuse(source, "The updated copy is not closed");
        errno = 0;
        if (!StorePaths::copyStoreFileToScratch(source, *info, place.updated())
            || ::chmod(place.updated().c_str(), original.st_mode & 0777) != 0)
            refuseErrno(place.updated(), "Cannot save the updated copy");
        syncFile(place.updated());
        require(place.updated(), nj::fsyncDir(place.archive / "updated"));
    }
    require(layout.archive, nj::atomicWriteFile(layout.archive / reportName, nj::dumpJson(report, 2), 0600));
}

std::string archiveName(const AppPaths::Profile &profile)
{
    const auto now = std::time(nullptr);
    struct tm at{};
    ::gmtime_r(&now, &at);
    const auto base = std::format("go-back-{:04}{:02}{:02}-{:02}{:02}{:02}", at.tm_year + 1900, at.tm_mon + 1, at.tm_mday,
        at.tm_hour, at.tm_min, at.tm_sec);
    auto name = base;
    for (int attempt = 2; present(fs::path(profile.data) / name) || present(fs::path(profile.state) / name); ++attempt)
        name = std::format("{}-{}", base, attempt);
    return name;
}

Json goBackChecked(const StoreGeneration &generation, bool preview, const std::function<bool()> &stopped)
{
    const auto &profile = generation.profile();
    generation.checkAdoptionProfile();
    const Layout root(profile, "go-back");
    bool resumed = false;
    if (present(root.note)) {
        step("resuming");
        const DirectoryLock owner(profile.state);
        if (const auto note = readNote(root.note); pending(note)) {
            const Layout layout(profile, nj::getString(*note, "archive"));
            resumed = true;
            const bool done = switched(layout, *note), upgraded = present(root.generations / selectorName);
            if (preview && !(done && upgraded))
                refuse(layout.note, done ? "The older library is back. Run go-back without --preview to finish."
                                         : "An earlier return was interrupted. Run go-back without --preview to repeat it.");
            if (!done) undo(layout, *note);
            else if (!preview)
                if (auto result = finish(layout, *note); !upgraded) return result;
        }
    }
    if (!present(root.generations / selectorName)) {
        const auto note = readNote(root.note);
        refuse(root.data, !note ? "The older library is already in use"
            : "The older library is already in use. The newer one is kept in "
                + (root.data / nj::getString(*note, "archive")).string());
    }
    if (StoreGeneration::legacyAdoption(profile) == StoreGeneration::LegacyAdoption::Active)
        refuse(root.data, "The upgraded library still needs the older databases. Start Muzaiten once with the upgraded "
            "library, quit it and run go-back again.");

    if (const auto folder = AppPaths::unpairedDir(profile); !resumed && !folder.empty())
        refuse(folder, "Another library may use the settings or databases in this folder too, so this command does not "
            "change them. The current library keeps working.");

    const Layout layout(profile, archiveName(profile));
    auto opened = prepare(generation, layout, stopped);
    auto result = report(opened.changes, preview);
    opened.source->recheck();
    if (const auto note = readNote(root.note); pending(note) && !switched(Layout(profile, nj::getString(*note, "archive")), *note))
        refuse(root.note, "Another return to the older library was interrupted. Run go-back again to repeat it.");
    if (preview) return result;

    const DirectoryLock generations(layout.generations);
    result["archive"] = layout.archive.string();
    result["state_archive"] = layout.stateArchive().string();
    Json note;
    try {
        step("prepared");
        stage(layout, opened, result);
        step("staged");
        opened.source->recheck();
        // The newer library stays in use while the older databases move away, which only a settled adoption allows.
        if (StoreGeneration::legacyAdoption(profile) != StoreGeneration::LegacyAdoption::Settled)
            refuse(layout.data, "The upgraded library still needs the older databases");
        if (stopped && stopped()) refuse(layout.data, "Going back was cancelled");
        const auto selected = muzaiten::domain::HistoryPath::readSelectedGeneration(profile);
        note = newNote(layout, muzaiten::domain::detail::checkedResult(selected).generation.text());
    } catch (const std::exception &) {
        removeStaging(layout);
        throw;
    }
    exchange(layout, note);
    return finish(layout, std::move(note));
}

} // namespace

StepHook setStepHookForTesting(StepHook hook)
{
    return std::exchange(stepHook, std::move(hook));
}

// The selector leaves only with the switch, so a record without one means the listener chose.
bool keepsOlderLibrary(const AppPaths::Profile &profile)
{
    const Layout layout(profile, "go-back");
    return present(layout.note) && !present(layout.generations / selectorName);
}

bool interrupted(const AppPaths::Profile &profile)
{
    const auto note = readNote(Layout(profile, "go-back").note);
    if (!pending(note)) return false;
    try {
        return !switched(Layout(profile, nj::getString(*note, "archive")), *note);
    } catch (const StartupStorage::Failure &) {
        return false;
    }
}

void completeRecord(const AppPaths::Profile &profile)
{
    const auto path = Layout(profile, "go-back").note;
    if (!pending(readNote(path))) return;
    const DirectoryLock owner(profile.state);
    const auto note = readNote(path);
    if (!pending(note)) return;
    const Layout layout(profile, nj::getString(*note, "archive"));
    if (!switched(layout, *note)) refuse(path, "An earlier return was interrupted. Run go-back again first.");
    (void)finish(layout, *note);
}

Json goBack(const StoreGeneration &generation, bool preview, const std::function<bool()> &stopped)
{
    try {
        return goBackChecked(generation, preview, stopped);
    } catch (const muzaiten::domain::detail::Failure &failure) {
        refuse(generation.profile().installationPath(), failure.error.detail);
    } catch (const StoreGeneration::Refusal &failure) {
        refuse(failure.path, failure.what());
    } catch (const muzaiten::musicdata::CodecError &failure) {
        refuse(generation.profile().installationPath(), failure.what());
    }
}

int runGoBack(const std::vector<std::string> &arguments, bool json, const StoreGeneration &generation,
    const std::function<bool()> &stopped)
{
    const bool preview = arguments == std::vector<std::string>{"--preview"};
    if (!arguments.empty() && !preview) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge go-back [--preview]\n";
        return 1;
    }
    auto result = goBack(generation, preview, stopped);
    const auto text = nj::getString(result, "text");
    result.erase("text");
    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << nj::dumpJson(result) << '\n';
        return 0;
    }
    out << text;
    if (preview) out << "Nothing was written. Run the command without --preview to go back.\n";
    else {
        const auto archive = nj::getString(result, "archive");
        out << "The older library is in use again. The newer one is in " << archive << "/generations. The older databases as "
            "they were at the upgrade are in " << archive << "/originals and " << nj::getString(result, "state_archive")
            << "/originals.\n";
    }
    return 0;
}

} // namespace LegacyReturn
