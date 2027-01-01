#include "CatalogueContents.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/CoreSql.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/SourceIndexWriter.h"
#include "domain/binding/FileContentProof.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "projections/CatalogueCompiler.h"
#include "scanner/FileTagCapture.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>

namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
using namespace muzaiten::projections;
using catalogue_contents::contents;
using catalogue_contents::firstDifference;

namespace {

std::string mint(std::string_view kind) { return md::TypeId::mint(kind).format(); }

md::Value text(std::string_view value) { return md::stringValue(value); }

template<std::size_t Count>
domain::CatalogueItem record(md::RecordKind kind, const std::string &id, std::pair<std::string_view, md::Value> (&&fields)[Count])
{
    auto body = md::object();
    for (auto &[name, value] : fields) md::setMember(body, name, std::move(value));
    md::setMember(body, "id", text(id));
    return {kind, md::encodeRecord(body)};
}

domain::CatalogueItem link(const std::string &origin, std::string from, std::string_view relation, std::string to,
                           std::string_view state = "accepted", const std::vector<std::string> &supersedes = {},
                           std::string id = {})
{
    if (relation == "same-as" && from > to) std::swap(from, to);
    md::Value::Array parents;
    for (const auto &parent : supersedes) parents.push_back(text(parent));
    return record(md::RecordKind::Link, id.empty() ? mint("link") : id,
        {{"origin", text(origin)}, {"from", text(from)}, {"relation", text(relation)}, {"to", text(to)},
         {"state", text(state)}, {"at", md::Value{std::uint64_t{1}}}, {"supersedes", md::Value{std::move(parents)}}});
}

// A Core store with two scan roots of small stand-in files. The tags come from
// the test, so no file needs to hold audio.
class Library {
public:
    struct File {
        std::size_t root = 0;
        std::string relative;
        std::string id, recording;
        std::int64_t version = 0;
        bool present = true;
    };

    explicit Library(const std::filesystem::path &base, unsigned seed) : random(seed)
    {
        const auto profileRoot = base / "profile";
        std::filesystem::create_directories(profileRoot);
        NT_COMPARE(::chmod(profileRoot.c_str(), 0700), 0);
        // In byte order "music-b/..." precedes "music/...", unlike the roots.
        roots = {(base / "music").string(), (base / "music-b").string()};
        for (const auto &root : roots) std::filesystem::create_directories(root);
        const AppPaths::Profile profile{profileRoot.string(), (profileRoot / "data").string(), (profileRoot / "state").string(),
            (profileRoot / "cache").string(), (profileRoot / "config").string()};
        const auto checked = domain::HistoryPath::checked(profile, domain::GenerationId::mint());
        NT_VERIFY(checked.has_value());
        path.emplace(*checked);
        std::optional<domain::CoreResult<void>> ready;
        owner = std::make_unique<domain::DomainCoordinator>(*path, domain::DomainOpen::InitializePair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);
        NT_VERIFY(library.open((base / "library.sqlite").string()));
        auto reader = domain::CoreStore::open(path->corePath());
        NT_VERIFY(reader.has_value());
        installation = *reader->installation();
        for (const auto &root : roots) scans.push_back(*run(domain::BeginFileScan{root}).fileScan);
    }

    ~Library()
    {
        bool stopped = false;
        owner->close([&] { stopped = true; });
        (void)nt::waitFor([&] { return stopped; }, 10000);
    }

    domain::CoreResult<domain::CoreCommandOutcome> submit(decltype(domain::CoreCommand::body) body, std::string_view kind,
                                                          std::optional<std::uint64_t> frontier = {})
    {
        std::optional<domain::CoreResult<domain::CoreCommandOutcome>> result;
        const auto id = kind == "command" ? "cmd-" + std::to_string(++serial) : mint(kind);
        const auto request = owner->submit(owner->aliveToken(), domain::CoreCommand{id, std::move(body), frontier},
            [&](auto value) { result = std::move(value); });
        if (!request) return std::unexpected(request.error());
        if (!nt::waitFor([&] { return result.has_value(); }, 10000))
            return std::unexpected(domain::CoreError{domain::CoreErrorCode::Busy, "Command timed out"});
        return std::move(*result);
    }

    domain::CoreCommandOutcome run(decltype(domain::CoreCommand::body) body, std::string_view kind = "command")
    {
        auto result = submit(std::move(body), kind);
        NT_VERIFY2(result.has_value(), result ? "" : result.error().detail);
        return result ? std::move(*result) : domain::CoreCommandOutcome{};
    }

    std::string fullPath(const File &file) const { return roots[file.root] + '/' + file.relative; }
    std::size_t pick(std::size_t count) { return std::uniform_int_distribution<std::size_t>(0, count - 1)(random); }
    bool chance(int percent) { return pick(100) < static_cast<std::size_t>(percent); }

    void write(const File &file)
    {
        const auto full = fullPath(file);
        std::filesystem::create_directories(std::filesystem::path(full).parent_path());
        NT_VERIFY(nt::writeFile(full, std::string(100 + pick(400), 'x')));
        const timespec times[2]{{1700000000 + ++clock, 0}, {1700000000 + clock, 5}};
        NT_COMPARE(::utimensat(AT_FDCWD, full.c_str(), times, 0), 0);
    }

    MetadataBlob::FullMetadata tags(const File &file)
    {
        static const std::vector<std::string> artists{"Aru Velm", "ARU VELM", "Bono Tisk", "Cela & Dorn", "Eska", "Zumi Pell", "Åke Örn"};
        static const std::vector<std::string> albums{"First Light", "Second Light", "Blue", "Tides"};
        MetadataBlob::FullMetadata out;
        const auto set = [&](const char *name, std::string value) { out.tags[name] = {std::move(value)}; };
        // Most files of a folder agree on the album, its artist and its date.
        const auto folder = std::filesystem::path(file.relative).parent_path().string();
        const auto album = (folder.size() + pick(2)) % albums.size();
        if (chance(95)) set("TITLE", "Song " + std::to_string(pick(30)));
        if (chance(93)) set("ARTIST", artists[pick(artists.size())]);
        if (chance(85)) set("ALBUMARTIST", artists[chance(85) ? (folder.size() * 2 + album) % artists.size() : pick(artists.size())]);
        if (chance(92)) set("ALBUM", albums[chance(90) ? album : pick(albums.size())]);
        if (chance(80)) set("TRACKNUMBER", std::to_string(1 + pick(12)));
        if (chance(20)) set("DISCNUMBER", std::to_string(1 + pick(2)));
        if (chance(90)) set("DATE", std::to_string(1990 + (chance(90) ? album : pick(3))));
        if (chance(50)) out.tags["GENRE"] = {"Ambient", std::vector<std::string>{"Folk", "Dub", "Noise"}[pick(3)]};
        if (chance(35)) set("MUSICBRAINZ_TRACKID", std::format("00000000-0000-4000-8000-{:012}", pick(12)));
        if (chance(20)) set("MUSICBRAINZ_ALBUMID", std::format("00000000-0000-4000-9000-{:012}", album));
        out.rawRatingFields = true;
        out.codec = "FLAC";
        return out;
    }

    void place(File &file, bool present)
    {
        const auto witness = present ? scanPathWitness(fullPath(file)) : std::nullopt;
        const auto outcome = run(domain::UpdateFilePlacements{scans[file.root], {ScanFileChange{file.relative,
            file.id.empty() ? std::nullopt : std::optional(file.version),
            witness ? std::optional(witness->signature) : std::nullopt, present && !file.id.empty()}}, {}});
        file.id = outcome.filePlacements.front().file;
        file.version = outcome.filePlacements.front().version;
        file.present = present;
    }

    void capture(File &file)
    {
        const auto full = fullPath(file);
        const auto witness = scanPathWitness(full);
        NT_VERIFY(witness.has_value());
        const auto encoded = MetadataBlob::encode(tags(file));
        Track track;
        track.path = full;
        track.codec = "FLAC";
        track.fileSize = witness->signature.size;
        track.fileMtime = witness->signature.mtimeSeconds;
        track.durationMs = 1000 * static_cast<std::int64_t>(60 + pick(200));
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
        const auto outcome = run(domain::CompleteFileCapture{
            {scans[file.root], file.relative, {file.id, file.version}, witness->signature}, *witness,
            muzaiten::scanner::fileTagCaptureFromTrack(track), {}, {}});
        file.version = outcome.fileCapture->handle.version;
        file.recording = outcome.fileCapture->recording;
    }

    void add()
    {
        static const std::vector<std::string> folders{"a", "a", "a/one", "b c", ""};
        File file;
        file.root = pick(roots.size());
        const auto &folder = folders[pick(folders.size())];
        file.relative = (folder.empty() ? "" : folder + '/') + std::format("{:03} {}.flac", pick(1000), ++serial);
        write(file);
        place(file, true);
        if (chance(90)) capture(file);
        files.push_back(std::move(file));
    }

    void bind()
    {
        // The pair settles its own records after a command, which moves the cut.
        std::string error;
        for (int attempt = 0; attempt < 50; ++attempt) {
            auto reader = domain::CoreStore::open(path->corePath());
            const auto cut = *reader->installation();
            auto sorted = roots;
            std::ranges::sort(sorted);
            const auto result = submit(domain::ApplyFileBindings{cut.localGeneration, *reader->committedWriteStamp(), 27, sorted,
                true, true, true, true, 64}, "command", cut.frontier);
            if (result) return;
            error = result.error().detail;
            (void)nt::waitFor([] { return false; }, 10);
        }
        NT_VERIFY2(error.empty(), error);
    }

    std::vector<File *> captured()
    {
        std::vector<File *> out;
        for (auto &file : files)
            if (!file.recording.empty()) out.push_back(&file);
        return out;
    }

    // Returns a name of the edit, and whether a refresh may need a full build.
    std::pair<std::string, bool> edit()
    {
        const auto held = captured();
        const auto recording = [&] { return held[pick(held.size())]->recording; };
        auto kind = held.empty() ? 0 : pick(100);
        if (kind < 22) return add(), std::pair("add", false);
        // An unplugged root soon returns.
        if ((offline[0] || offline[1]) && chance(30)) kind = 99;
        auto &file = *(held.empty() ? &files.front() : held[pick(held.size())]);
        if (kind < 34) return place(file, !file.present || chance(40)), std::pair(file.present ? "return" : "remove", false);
        if (kind < 48) {
            write(file);
            place(file, true);
            if (chance(85)) capture(file);
            return {"retag", false};
        }
        if (kind < 52) {
            write(file);
            place(file, true);
            const auto witness = scanPathWitness(fullPath(file));
            run(domain::DeferFileCapture{{scans[file.root], file.relative, {file.id, file.version}, witness->signature}});
            ++file.version;
            return {"unreadable", false};
        }
        if (kind < 64) {
            const auto score = chance(80) ? std::optional<unsigned>(static_cast<unsigned>(pick(11) * 10)) : std::nullopt;
            run(domain::EditAnnotation{installation.listener, recording(), ++clock, domain::RatingEdit{score}, {}}, "edit");
            return {"rate", false};
        }
        if (kind < 72) {
            const auto key = std::vector{domain::RadioAnnotation::NeverRadio, domain::RadioAnnotation::NoLearn,
                domain::RadioAnnotation::ContentPin}[pick(3)];
            run(domain::EditRadioAnnotations{key, ++clock,
                {{key == domain::RadioAnnotation::ContentPin ? file.id : recording(), chance(60)}}});
            return {"radio flag", false};
        }
        if (kind < 82) {
            bind();
            return {"bindings", false};
        }
        if (kind < 90) {
            const auto from = recording(), to = recording();
            if (from == to) return {"nothing", false};
            const auto id = mint("link");
            run(batch({link(installation.writerOrigin, from, "same-as", to, "accepted", {}, id)}));
            joined.push_back({from, to, id});
            return {"same recording", false};
        }
        if (kind < 93) {
            if (joined.empty()) return {"nothing", false};
            const auto [from, to, id] = joined[pick(joined.size())];
            std::erase_if(joined, [&](const auto &entry) { return std::get<2>(entry) == id; });
            run(batch({link(installation.writerOrigin, from, "same-as", to, "retracted", {id})}));
            return {"separate recordings", false};
        }
        if (kind < 95) {
            // A chosen edition with its own title, and a file placed on it.
            const auto release = mint("release"), track = mint("track");
            auto slot = md::object();
            md::setMember(slot, "id", text(track));
            md::setMember(slot, "position", md::Value{std::uint64_t{1 + pick(9)}});
            md::setMember(slot, "title", text("Chosen " + std::to_string(pick(9))));
            md::Value::Array slots, media;
            slots.push_back(std::move(slot));
            auto medium = md::object();
            md::setMember(medium, "position", md::Value{std::uint64_t{1}});
            md::setMember(medium, "tracks", md::Value{std::move(slots)});
            media.push_back(std::move(medium));
            auto body = record(md::RecordKind::Release, release, {{"media", md::Value{std::move(media)}}});
            if (chance(40)) {
                auto titled = md::decodeRecord(body.body);
                md::setMember(titled, "title", text("Edition " + std::to_string(pick(9))));
                body.body = md::encodeRecord(titled);
            }
            run(batch({std::move(body), link(installation.writerOrigin, track, "plays-recording", file.recording),
                link(installation.writerOrigin, file.id, "file-of", track)}));
            editions.push_back(release);
            return {"edition", false};
        }
        if (kind < 99) {
            if (editions.empty()) return {"nothing", false};
            auto fields = md::object(), value = md::object();
            md::setMember(fields, "title", text("Described " + std::to_string(pick(9))));
            md::setMember(fields, "released", text(std::to_string(1980 + pick(9))));
            md::setMember(value, "service", text("fixture"));
            md::setMember(value, "item", text("album"));
            md::setMember(value, "key", text("k"));
            md::setMember(value, "fields", std::move(fields));
            run(batch({record(md::RecordKind::Evidence, mint("evidence"), {{"subject", text(editions[editions.size() - 1 - pick(std::min<std::size_t>(3, editions.size()))])},
                {"origin", text(installation.writerOrigin)}, {"kind", text("catalogue-metadata/1")}, {"value", std::move(value)},
                {"at", md::Value{std::uint64_t(++clock)}}, {"method", text("observed")}, {"attribution", md::object()}})}));
            return {"edition details", false};
        }
        const auto root = offline[1] ? 1 : offline[0] ? 0 : pick(roots.size());
        offline[root] = !offline[root];
        run(domain::FinishFileScan{scans[root], !offline[root],
            offline[root] ? ScanRootAvailability::Unavailable : ScanRootAvailability::Available, {}});
        return {"root availability", true};
    }

    domain::AdmitCatalogue batch(std::vector<domain::CatalogueItem> records) const
    {
        domain::AdmitCatalogue out;
        out.carrier = md::Carrier::Mlb;
        out.origin = installation.writerOrigin;
        out.records = std::move(records);
        return out;
    }

    std::mt19937 random;
    std::vector<std::string> roots;
    std::optional<domain::HistoryPath> path;
    std::unique_ptr<domain::DomainCoordinator> owner;
    Database library{"catalogue-refresh"};
    domain::CoreInstallation installation;
    std::vector<domain::FileScanToken> scans;
    std::vector<File> files;
    std::vector<std::tuple<std::string, std::string, std::string>> joined;
    std::vector<std::string> editions;
    bool offline[2]{};
    std::int64_t clock = 0;
    int serial = 0;
};

// Statements that finished since the last reset, and those among them that read
// the captures of the files.
std::atomic<int> statements, captureReads;
// Work of the search for moved files that runs when a store is upgraded.
std::atomic<int> movedSearchSteps;

int countStatements(sqlite3 *db, char **, const void *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *statement, void *) {
        const char *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        ++statements;
        captureReads += sql && std::string_view(sql).contains("JOIN ops_file_capture c");
        if (sql && std::string_view(sql).starts_with("SELECT DISTINCT k.to_term FROM ops_binding_source"))
            movedSearchSteps = sqlite3_stmt_status(static_cast<sqlite3_stmt *>(statement), SQLITE_STMTSTATUS_VM_STEP, 1);
        return 0;
    }, nullptr);
}

} // namespace

class CatalogueRefreshTest final {
public:
    NT_SUITE(CatalogueRefreshTest)
        NT_CASE(randomEditsMatchFullBuild)
        NT_CASE(refreshTakesOverRatingOverlay)
        NT_CASE(movedFileLeavesNoFormerRow)
        NT_CASE(replacedSongDoesNotKeepTheRating)
        NT_CASE(unlistedChangeAsksForFullBuild)
        NT_CASE(moreFilesNeedNoMoreStatements)
        NT_CASE(oneBuildServesEveryReader)
        NT_CASE(upgradeReadsOnlyMovedFiles)
        NT_CASE(damageInAnExcludedFolderIsNotRead)
    NT_END_SUITE()

    void randomEditsMatchFullBuild();
    void refreshTakesOverRatingOverlay();
    void movedFileLeavesNoFormerRow();
    void replacedSongDoesNotKeepTheRating();
    void unlistedChangeAsksForFullBuild();
    void moreFilesNeedNoMoreStatements();
    void oneBuildServesEveryReader();
    void upgradeReadsOnlyMovedFiles();
    void damageInAnExcludedFolderIsNotRead();
};

// MUZAITEN_REFRESH_SEED and MUZAITEN_REFRESH_EDITS choose another or a longer
// run.
void CatalogueRefreshTest::randomEditsMatchFullBuild()
{
    const auto number = [](const char *name, unsigned fallback) {
        const auto *value = std::getenv(name);
        return value ? static_cast<unsigned>(std::strtoul(value, nullptr, 10)) : fallback;
    };
    const auto seed = number("MUZAITEN_REFRESH_SEED", 1);
    const auto edits = number("MUZAITEN_REFRESH_EDITS", 160);
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), seed);
    for (int i = 0; i < 45; ++i) music.add();

    const auto cachePath = catalogueProjectionPath(music.path->corePath());
    const auto rebuild = [&] {
        CatalogueRegistry::invalidate(cachePath);
        const auto built = compileCatalogueProjection(music.library, music.path->corePath());
        NT_VERIFY(built.ok && built.snapshot);
        return built.snapshot;
    };
    auto held = rebuild();
    std::map<std::string, int> refreshed, rebuilt;
    unsigned done = 0;
    while (done < edits) {
        std::string names;
        bool full = false;
        for (auto run = 1 + (music.chance(25) ? music.pick(5) : 0); run > 0; --run, ++done) {
            const auto [name, broad] = music.edit();
            names += name + ", ";
            full |= broad;
        }
        auto core = domain::CoreStore::open(music.path->corePath());
        NT_VERIFY(core.has_value());
        auto current = currentCatalogue(music.library, music.path->corePath(), *core);
        ++(current ? refreshed : rebuilt)[names];
        NT_VERIFY2(current || full, std::format("seed {} edit {} ({}) needed a full build", seed, done, names));
        // A rating keeps the revision, and readers overlay it until the next
        // refresh. That one has to bring it into the rows.
        if (current == held) continue;
        const auto reference = rebuild();
        if (!current) {
            held = reference;
            continue;
        }
        const auto before = contents(*held);
        const auto difference = firstDifference(contents(*current), contents(*reference));
        NT_VERIFY2(difference.empty(), std::format("seed {} edit {} ({}){}", seed, done, names, difference));
        NT_VERIFY(contents(*held) == before);

        // Continue from the refreshed snapshot, and at times from its file.
        CatalogueRegistry::publishCached(cachePath, current);
        if (current->isPatched() && music.chance(20)) {
            NT_VERIFY(persistCatalogue(cachePath) == PersistedCatalogue::Written);
            const auto written = CatalogueRegistry::latest(cachePath);
            NT_VERIFY(written && !written->isPatched());
            const auto changed = firstDifference(contents(*written), contents(*current));
            NT_VERIFY2(changed.empty(), std::format("seed {} edit {} written{}", seed, done, changed));
            current = written;
        }
        held = current;
    }
    NT_VERIFY(refreshed.size() > 5);
}

void CatalogueRefreshTest::refreshTakesOverRatingOverlay()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 3);
    while (music.captured().size() < 5) music.add();
    const auto cachePath = catalogueProjectionPath(music.path->corePath());
    NT_VERIFY(compileCatalogueProjection(music.library, music.path->corePath()).ok);
    const auto &file = *music.captured().front();
    const auto overlayVersion = [&] { return CatalogueRegistry::deltaFor(cachePath)->version(); };
    const auto rowRating = [&](std::uint64_t overlayBefore) {
        auto core = domain::CoreStore::open(music.path->corePath());
        const auto current = currentCatalogue(music.library, music.path->corePath(), *core, {}, nullptr, overlayBefore);
        NT_VERIFY(current != nullptr);
        const auto row = current->findFirstTrackByPath(music.fullPath(file));
        NT_VERIFY(row.has_value());
        return current->tracks()[*row].effectiveRating;
    };
    music.run(domain::EditAnnotation{music.installation.listener, file.recording, 1, domain::RatingEdit{70}, {}}, "edit");
    const auto overlay = CatalogueRegistry::deltaFor(cachePath);
    overlay->setRatingByPath(music.fullPath(file), 70);
    NT_VERIFY(rowRating(overlayVersion()) != 70 && !overlay->isEmpty());

    // A rating set after the snapshot began can be missing from the rows.
    const auto earlier = overlayVersion();
    overlay->setRatingByPath(music.fullPath(file), 70);
    music.add();
    NT_COMPARE(rowRating(earlier), 70);
    NT_VERIFY(!overlay->isEmpty());

    music.add();
    NT_COMPARE(rowRating(overlayVersion()), 70);
    NT_VERIFY(overlay->isEmpty());
}

// A file that an older library recorded keeps its identity when it moves.
void CatalogueRefreshTest::movedFileLeavesNoFormerRow()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 5);
    while (music.captured().size() < 5) music.add();
    const auto cachePath = catalogueProjectionPath(music.path->corePath());
    NT_VERIFY(compileCatalogueProjection(music.library, music.path->corePath()).ok);
    auto &file = *music.captured().front();
    const auto former = music.fullPath(file), moved = "0 moved/" + std::filesystem::path(former).filename().string();
    sqlite3 *raw = nullptr;
    NT_COMPARE(sqlite3_open_v2(music.path->corePath().filePath().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
    const auto change = std::format("UPDATE ops_file_placement SET relative_path='{}',pending=1 WHERE file_rid="
        "(SELECT rid FROM identity WHERE public_id='{}')", moved, file.id);
    NT_COMPARE(sqlite3_exec(raw, change.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    NT_COMPARE(sqlite3_changes(raw), 1);
    sqlite3_close(raw);
    file.relative = moved;
    std::filesystem::create_directories(std::filesystem::path(music.fullPath(file)).parent_path());
    std::filesystem::rename(former, music.fullPath(file));
    music.capture(file);

    auto core = domain::CoreStore::open(music.path->corePath());
    const auto current = currentCatalogue(music.library, music.path->corePath(), *core);
    NT_VERIFY(current != nullptr);
    NT_VERIFY(!current->findFirstTrackByPath(former) && current->findFirstTrackByPath(music.fullPath(file)));
    CatalogueRegistry::invalidate(cachePath);
    const auto reference = compileCatalogueProjection(music.library, music.path->corePath()).snapshot;
    NT_VERIFY(reference != nullptr);
    const auto difference = firstDifference(contents(*current), contents(*reference));
    NT_VERIFY2(difference.empty(), difference);
}

void CatalogueRefreshTest::replacedSongDoesNotKeepTheRating()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 3);
    while (music.captured().size() < 5) music.add();
    const auto cachePath = catalogueProjectionPath(music.path->corePath());
    NT_VERIFY(compileCatalogueProjection(music.library, music.path->corePath()).ok);
    auto &file = *music.captured().front();
    auto &other = *music.captured().back();
    const auto former = file.recording;
    const auto overlay = CatalogueRegistry::deltaFor(cachePath);
    for (const auto *rated : {&file, &other}) overlay->setRatingByPath(music.fullPath(*rated), 100);
    overlay->setRatingByRecording(former, 100);
    // Different audio takes the place of the song. Radio reads first and names no overlay version.
    while (file.recording == former) {
        music.write(file);
        music.place(file, true);
        music.capture(file);
    }
    auto core = domain::CoreStore::open(music.path->corePath());
    const auto current = currentCatalogue(music.library, music.path->corePath(), *core);
    NT_VERIFY(current != nullptr);
    const auto shown = [&](const Library::File &wanted) {
        return overlay->snapshot().ratingFor(music.fullPath(wanted), wanted.recording, {}, {});
    };
    NT_VERIFY(!shown(file));
    NT_VERIFY(shown(other) && overlay->snapshot().ratingFor({}, former, {}, {}));
}

void CatalogueRefreshTest::unlistedChangeAsksForFullBuild()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 7);
    for (int i = 0; i < 5; ++i) music.add();
    const auto cachePath = catalogueProjectionPath(music.path->corePath());
    const auto refresh = [&] {
        auto core = domain::CoreStore::open(music.path->corePath());
        NT_VERIFY(core.has_value());
        return currentCatalogue(music.library, music.path->corePath(), *core);
    };
    NT_VERIFY(!refresh());
    const auto built = compileCatalogueProjection(music.library, music.path->corePath());
    NT_VERIFY(built.ok && refresh() == built.snapshot);
    music.add();
    music.place(music.files.back(), false);
    NT_VERIFY(refresh() && refresh()->isPatched());
    music.run(domain::SetOriginTrust{mint("origin"), domain::UserTrust::Grant});
    NT_VERIFY(!refresh());
}

void CatalogueRefreshTest::moreFilesNeedNoMoreStatements()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 11);
    const auto addRead = [&](int count) {
        for (int i = 0; i < count; ++i) {
            music.add();
            if (music.files.back().recording.empty()) music.capture(music.files.back());
        }
        // The owner stores the summaries after a scan.
        std::optional<domain::CoreResult<std::size_t>> stored;
        music.owner->backfillFileSummaries(music.owner->aliveToken(), 500, [&](auto value) { stored = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return stored.has_value(); }, 10000) && stored->has_value());
    };
    NT_COMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(countStatements)), SQLITE_OK);
    const auto cost = [&] {
        CatalogueRegistry::invalidate(catalogueProjectionPath(music.path->corePath()));
        statements = captureReads = 0;
        const auto built = compileCatalogueProjection(music.library, music.path->corePath());
        NT_VERIFY(built.ok);
        // The list, and the slots that a scan gave its files. The rows of the
        // files come from their stored summaries.
        NT_COMPARE(captureReads.load(), 2);
        NT_COMPARE(built.snapshot->trackCount(), music.files.size());
        return statements.load();
    };
    addRead(20);
    const auto few = cost();
    addRead(60);
    const auto many = cost();
    sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(countStatements));
    NT_VERIFY2(many - few < 20, std::format("{} statements for 20 files, {} for 80", few, many));
}

void CatalogueRefreshTest::oneBuildServesEveryReader()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 13);
    for (int i = 0; i < 12; ++i) music.add();
    const auto cachePath = catalogueProjectionPath(music.path->corePath());

    // Another reader asks while the library list builds, and gives up or waits.
    auto turn = CatalogueBuildTurn::take(cachePath);
    NT_VERIFY(turn != nullptr);
    NT_VERIFY(!CatalogueBuildTurn::take(cachePath));
    NT_VERIFY(!CatalogueBuildTurn::wait(cachePath, [] { return true; }));
    CatalogueCompileResult shared;
    std::atomic<bool> done = false;
    std::jthread search([&] {
        Database settings{"catalogue-share"};
        if (settings.open((temp.path() / "library.sqlite").string()))
            shared = sharedCatalogueProjection(settings, music.path->corePath(), {}, [] { return false; });
        done = true;
    });
    const auto built = compileCatalogueProjection(music.library, music.path->corePath());
    NT_VERIFY(built.ok && !done);
    NT_COMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(countStatements)), SQLITE_OK);
    captureReads = 0;
    turn.reset();
    search.join();
    NT_VERIFY(shared.ok && shared.snapshot == built.snapshot);
    NT_COMPARE(captureReads.load(), 0);

    // Without a published list it builds one, and leaves the turn free.
    CatalogueRegistry::invalidate(cachePath);
    std::filesystem::remove(cachePath);
    const auto own = sharedCatalogueProjection(music.library, music.path->corePath(), {}, [] { return false; });
    sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(countStatements));
    NT_VERIFY(own.ok && captureReads > 0 && contents(*own.snapshot) == contents(*built.snapshot));
    NT_VERIFY(CatalogueBuildTurn::take(cachePath) != nullptr);
}

void CatalogueRefreshTest::upgradeReadsOnlyMovedFiles()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 17);
    const auto cost = [&] {
        NT_COMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(countStatements)), SQLITE_OK);
        const domain::detail::Database core(music.path->corePath().filePath(), true);
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(countStatements));
        movedSearchSteps = 0;
        domain::detail::Transaction tx(core);
        domain::detail::SourceIndexWriter::rebuildMoved(core, {});
        NT_VERIFY(movedSearchSteps > 0);
        return movedSearchSteps.load();
    };
    const auto add = [&](int count) {
        for (int i = 0; i < count; ++i) {
            music.add();
            if (music.files.back().recording.empty()) music.capture(music.files.back());
        }
    };
    add(10);
    const auto few = cost();
    add(50);
    NT_COMPARE(cost(), few);
}

void CatalogueRefreshTest::damageInAnExcludedFolderIsNotRead()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    Library music(temp.path(), 19);
    for (int i = 0; i < 30; ++i) {
        music.add();
        if (music.files.back().recording.empty()) music.capture(music.files.back());
    }
    std::optional<domain::CoreResult<std::size_t>> stored;
    music.owner->backfillFileSummaries(music.owner->aliveToken(), 500, [&](auto value) { stored = std::move(value); });
    NT_VERIFY(nt::waitFor([&] { return stored.has_value(); }, 10000) && stored->has_value());
    NT_VERIFY(music.library.setSetting("scan.excludedDirectories", R"(["b c"])"));
    const auto left = std::ranges::count_if(music.files, [](const auto &file) { return !file.relative.starts_with("b c/"); });
    NT_VERIFY(left > 0 && left < 30);
    {
        const domain::detail::Database core(music.path->corePath().filePath(), true);
        core.exec("UPDATE ops_binding_content SET file_device='1',file_inode='damaged' WHERE file_rid IN "
                  "(SELECT file_rid FROM ops_file_placement WHERE relative_path GLOB 'b c/*')");
        NT_VERIFY(sqlite3_changes(core.get()) > 0);
    }
    const auto built = compileCatalogueProjection(music.library, music.path->corePath());
    NT_VERIFY(built.ok);
    NT_COMPARE(built.snapshot->trackCount(), static_cast<std::size_t>(left));
}

NT_MAIN(CatalogueRefreshTest)
